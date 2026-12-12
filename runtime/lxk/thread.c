// Threads (clone with CLONE_VM|CLONE_THREAD on a host pthread), futex, thread exit, in-process execve.
#include "lxk.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define CLONE_VM 0x100
#define CLONE_VFORK 0x4000
#define CLONE_THREAD 0x10000
#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID 0x1000000

static atomic_int next_tid;
atomic_int lx_exiting;  // exit_group from a non-main thread: every thread leaves at its next syscall

struct lx_thread *lx_self(void) { return pthread_getspecific(LX_IOS_TSD_SLOT); }

void lx_thread_init(struct lx_thread *t) {
	t->tid = getpid();
	atomic_store(&next_tid, t->tid + 1);
	atomic_store(&lx_exiting, 0);
}

// ---- futex: one global lock and a waiter list. Correct (no lost wakeups: WAIT compares under the lock that
// WAKE takes); shortcut: O(waiters) per wake, fine until profiles say otherwise.
struct waiter { uint64_t addr; pthread_cond_t cv; int woken; struct waiter *next; };
static pthread_mutex_t fx = PTHREAD_MUTEX_INITIALIZER;
static struct waiter *waiters;

static long futex_wait(uint32_t *a, uint32_t val, const struct timespec *abs_rt) {
	pthread_mutex_lock(&fx);
	if (atomic_load((_Atomic uint32_t *)a) != val) { pthread_mutex_unlock(&fx); return -11; }  // EAGAIN
	struct waiter w = {.addr = (uint64_t)a, .woken = 0, .next = waiters};
	pthread_cond_init(&w.cv, NULL);
	waiters = &w;
	int rc = 0;
	while (!w.woken && !rc && !atomic_load(&lx_exiting))
		rc = abs_rt ? pthread_cond_timedwait(&w.cv, &fx, abs_rt) : pthread_cond_wait(&w.cv, &fx);
	for (struct waiter **p = &waiters; *p; p = &(*p)->next)
		if (*p == &w) { *p = w.next; break; }
	pthread_mutex_unlock(&fx);
	pthread_cond_destroy(&w.cv);
	return w.woken ? 0 : rc == ETIMEDOUT ? -110 : rc ? -4 : -4;  // ETIMEDOUT / EINTR (exiting)
}

// Wakes up to n waiters on a; then moves up to n2 of the rest to a2 (requeue). Returns the number woken (+moved).
static long futex_wake(uint64_t a, long n, uint64_t a2, long n2) {
	long woke = 0, moved = 0;
	pthread_mutex_lock(&fx);
	for (struct waiter *w = waiters; w; w = w->next) {
		if (w->addr != a || w->woken) continue;
		if (woke < n) { w->woken = 1; pthread_cond_signal(&w->cv); woke++; }
		else if (a2 && moved < n2) { w->addr = a2; moved++; }
	}
	pthread_mutex_unlock(&fx);
	return woke + moved;
}

static void wake_all(void) {
	pthread_mutex_lock(&fx);
	for (struct waiter *w = waiters; w; w = w->next) pthread_cond_signal(&w->cv);
	pthread_mutex_unlock(&fx);
}

// Linux timeout -> absolute CLOCK_REALTIME (what pthread_cond_timedwait takes on Darwin).
static struct timespec *to_abs(const struct timespec *t, int absolute, int realtime, struct timespec *out) {
	if (!t) return NULL;
	struct timespec now, rt;
	clock_gettime(CLOCK_REALTIME, &rt);
	if (absolute && realtime) { *out = *t; return out; }
	long long ns;
	if (absolute) { clock_gettime(CLOCK_MONOTONIC, &now); ns = (t->tv_sec - now.tv_sec) * 1000000000LL + (t->tv_nsec - now.tv_nsec); }
	else ns = t->tv_sec * 1000000000LL + t->tv_nsec;
	if (ns < 0) ns = 0;
	ns += rt.tv_nsec;
	out->tv_sec = rt.tv_sec + ns / 1000000000LL;
	out->tv_nsec = ns % 1000000000LL;
	return out;
}

static long sys_futex(struct lx_regs *r) {
	uint32_t *a = (uint32_t *)r->x[0];
	int op = (int)r->x[1] & 127, rt = (int)r->x[1] & 256;
	struct timespec ts;
	switch (op) {
	case 0: return futex_wait(a, (uint32_t)r->x[2], to_abs((const struct timespec *)r->x[3], 0, 0, &ts));
	case 9: return futex_wait(a, (uint32_t)r->x[2], to_abs((const struct timespec *)r->x[3], 1, rt, &ts));
	case 1: case 10: return futex_wake((uint64_t)a, (long)(int)r->x[2], 0, 0);
	case 3: return futex_wake((uint64_t)a, (long)(int)r->x[2], r->x[4], (long)r->x[3]);  // REQUEUE
	case 4:                                                                          // CMP_REQUEUE
		if (atomic_load((_Atomic uint32_t *)a) != (uint32_t)r->x[5]) return -11;
		return futex_wake((uint64_t)a, (long)(int)r->x[2], r->x[4], (long)r->x[3]);
	}
	return -38;
}

// ---- clone ----
// Resumes guest code with every register from *r: sp = r->sp, pc = r->pad (the svc stub's `ldp x16, x30` that
// pops the guest's x16/x30 from [sp]). x16 is the branch register: the stub reloads it.
void lxk_resume(const struct lx_regs *r) __attribute__((noreturn));
__asm__(
	".text\n.p2align 2\n.globl _lxk_resume\n_lxk_resume:\n"
	"  ldr x1, [x0, #248]\n  mov sp, x1\n"
	"  ldr x1, [x0, #256]\n  msr nzcv, x1\n"
	"  ldr x16, [x0, #264]\n"
	"  ldp x2, x3, [x0, #16]\n  ldp x4, x5, [x0, #32]\n  ldp x6, x7, [x0, #48]\n"
	"  ldp x8, x9, [x0, #64]\n  ldp x10, x11, [x0, #80]\n  ldp x12, x13, [x0, #96]\n  ldp x14, x15, [x0, #112]\n"
	"  ldr x17, [x0, #136]\n  ldp x19, x20, [x0, #152]\n  ldp x21, x22, [x0, #168]\n  ldp x23, x24, [x0, #184]\n"
	"  ldp x25, x26, [x0, #200]\n  ldp x27, x28, [x0, #216]\n  ldp x29, x30, [x0, #232]\n"
	"  ldp x0, x1, [x0, #0]\n  br x16\n");

struct start { struct lx_regs regs; struct lx_thread *thr; };

static void *thread_main(void *p) {
	struct start *s = p;
	struct lx_regs r = s->regs;
	pthread_setspecific(LX_IOS_TSD_SLOT, s->thr);
	free(s);
	static __thread uint8_t altstk[32 << 10];
	stack_t as = {.ss_sp = altstk, .ss_size = sizeof altstk};
	sigaltstack(&as, NULL);
	lxk_resume(&r);
}

static long sys_clone(struct lx_regs *r) {
	uint64_t flags = r->x[0], newsp = r->x[1], ptid = r->x[2], tls = r->x[3], ctid = r->x[4];
	if ((flags & (CLONE_VM | CLONE_THREAD)) != (CLONE_VM | CLONE_THREAD) || !newsp) return -38;  // processes: M4
	struct lx_thread *parent = lx_self(), *t = calloc(1, sizeof *t);
	struct start *s = malloc(sizeof *s);
	if (!t || !s) { free(t); free(s); return -12; }
	t->syscall = parent->syscall;
	t->x18 = parent->x18;
	t->tp = flags & CLONE_SETTLS ? tls : parent->tp;
	t->tid = atomic_fetch_add(&next_tid, 1);
	if (flags & CLONE_CHILD_CLEARTID) t->clear_child_tid = ctid;
	if (flags & CLONE_PARENT_SETTID) *(int32_t *)ptid = t->tid;
	if (flags & CLONE_CHILD_SETTID) *(int32_t *)ctid = t->tid;
	// Child: same registers, x0 = 0, sp = newsp. The stub pops guest x16/x30 from [sp] first, so push them.
	s->regs = *r;
	s->regs.x[0] = 0;
	uint64_t *top = (uint64_t *)newsp - 2;
	top[0] = r->x[16];
	top[1] = r->x[30];
	s->regs.sp = (uint64_t)top;
	s->thr = t;
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	int e = pthread_create(&th, &at, thread_main, s);
	pthread_attr_destroy(&at);
	if (e) { free(s); free(t); return -11; }
	return t->tid;
}

// Thread exit: CLONE_CHILD_CLEARTID handshake (musl's pthread_join waits on it), then end the host thread.
static void thread_exit(struct lx_thread *t) {
	if (t->clear_child_tid) {
		atomic_store((_Atomic int32_t *)t->clear_child_tid, 0);
		futex_wake(t->clear_child_tid, 1, 0, 0);
	}
	free(t);
	pthread_exit(NULL);
}

extern struct lx_thread *lx_main_thread;
void lxk_exit_main(int status) __attribute__((noreturn));

// Every syscall checks this first: after exit_group from another thread, threads leave as they come in.
void lx_check_exiting(struct lx_thread *t) {
	if (!atomic_load(&lx_exiting)) return;
	if (t == lx_main_thread) lxk_exit_main(-1);  // status already recorded
	thread_exit(t);
}

long sys_thread(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	struct lx_thread *t = lx_self();
	switch (nr) {
	case 98: return sys_futex(r);
	case 220: return sys_clone(r);
	case 178: return t->tid;
	case 96: t->clear_child_tid = r->x[0]; return t->tid;
	case 93:
		if (t == lx_main_thread) lxk_exit_main((int)r->x[0] & 0xff);  // shortcut: main-thread exit ends the guest
		thread_exit(t);
	case 94:
		if (t == lx_main_thread) lxk_exit_main((int)r->x[0] & 0xff);
		extern void lxk_set_status(int);
		lxk_set_status((int)r->x[0] & 0xff);
		atomic_store(&lx_exiting, 1);
		wake_all();
		thread_exit(t);
	case 221: {  // execve in this process: load the new image and jump to it
		// shortcut: old mappings, other threads and O_CLOEXEC fds are not torn down yet (M4 does it properly)
		uint64_t entry, sp;
		extern char lx_exe_path[];
		int e = lx_load((const char *)r->x[0], (char *const *)r->x[1], (char *const *)r->x[2], &entry, &sp);
		if (e) return e;
		strncpy(lx_exe_path, (const char *)r->x[0], 1023);
		t->tp = 0;
		extern void lxk_enter(uint64_t sp, uint64_t pc);
		lxk_enter(sp, entry);
	}
	}
	*handled = 0;
	return 0;
}
