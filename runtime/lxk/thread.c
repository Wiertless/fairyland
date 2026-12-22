// Threads (clone with CLONE_VM|CLONE_THREAD on a host pthread), futex, thread exit, in-process execve.
#include "lxk.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CLONE_VM 0x100
#define CLONE_VFORK 0x4000
#define CLONE_THREAD 0x10000
#define CLONE_SETTLS 0x80000
#define CLONE_PARENT_SETTID 0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID 0x1000000

_Atomic int lx_exiting;  // the guest is ending: every thread leaves at its next syscall
_Atomic int lx_main_leaving;

struct lx_thread *lx_self(void) { return pthread_getspecific(LX_IOS_TSD_SLOT); }

// Registry of live threads (for tgkill). Main thread is first.
static pthread_mutex_t reg = PTHREAD_MUTEX_INITIALIZER;
static struct lx_thread *threads;

void lx_thread_init(struct lx_thread *t) {
	t->tid = lx_pid;
	atomic_store(&lx_exiting, 0);
	atomic_store(&lx_main_leaving, 0);
	pthread_mutex_lock(&reg);
	threads = t;
	t->next = NULL;
	pthread_mutex_unlock(&reg);
}

int lx_thread_others(void) {  // live guest threads besides the main one
	pthread_mutex_lock(&reg);
	int n = 0;
	for (struct lx_thread *t = threads; t; t = t->next) n += t != lx_main_thread;
	pthread_mutex_unlock(&reg);
	return n;
}

struct lx_thread *lx_find_thread(int tid) {
	pthread_mutex_lock(&reg);
	struct lx_thread *t = threads;
	while (t && t->tid != tid) t = t->next;
	pthread_mutex_unlock(&reg);
	return t;
}

// Copies a NULL-terminated string vector into one host allocation (execve args live in the old image).
static char **dupvec(char *const *v) {
	size_t n = 0, bytes = 0;
	while (v && v[n]) bytes += strlen(v[n++]) + 1;
	char **out = malloc(sizeof *out * (n + 1) + bytes), *s = (char *)(out + n + 1);
	for (size_t i = 0; i < n; i++) { out[i] = s; s = stpcpy(s, v[i]) + 1; }
	out[n] = NULL;
	return out;
}

// execve's checks before the point of no return: path, permission, format. A "#!interp [arg]" script becomes
// interp [arg] script argv[1..] (Linux drops the script's argv[0]), up to 4 levels deep like Linux.
static int exec_prepare(char **path, char ***av, char *hp, size_t cap) {
	for (int depth = 0;; depth++) {
		int e = lx_path(-100, *path, hp, cap);
		if (e) return e;
		struct stat st;  // not access(X_OK): EPERM inside the iOS sandbox. Guest is root: any x bit will do.
		if (stat(hp, &st)) return (int)lx_err(errno);
		if (!S_ISREG(st.st_mode) || !(st.st_mode & 0111)) return -13;
		if ((e = lx_conv_maybe(hp))) return e;
		char head[256] = {0};
		int fd = open(hp, O_RDONLY | O_CLOEXEC);
		if (fd < 0) return (int)lx_err(errno);
		ssize_t k = read(fd, head, sizeof head - 1);
		close(fd);
		if (k >= 4 && !memcmp(head, "\x7f" "ELF", 4)) return 0;
		if (k < 2 || head[0] != '#' || head[1] != '!' || depth == 4) return -8;  // ENOEXEC (ELOOP past 4 on Linux)
		char *p = head + 2, *nl = strchr(p, '\n');
		if (!nl) return -8;  // first line longer than we read
		*nl = 0;
		while (*p == ' ' || *p == '\t') p++;
		char *interp = p;
		while (*p && *p != ' ' && *p != '\t') p++;
		char *arg = NULL;
		if (*p) {  // Linux passes the rest of the line (trailing blanks trimmed) as one argument
			*p++ = 0;
			while (*p == ' ' || *p == '\t') p++;
			char *end = p + strlen(p);
			while (end > p && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) *--end = 0;
			if (*p) arg = p;
		}
		if (!*interp) return -8;
		size_t n = 0;
		while ((*av)[n]) n++;
		char **v = malloc(sizeof *v * (n + 3)), **o = v;
		*o++ = interp;
		if (arg) *o++ = arg;
		*o++ = *path;
		for (size_t i = 1; i < n; i++) *o++ = (*av)[i];
		*o = NULL;
		char **nv = dupvec(v);
		free(v);
		free(*av);
		*av = nv;
		free(*path);
		*path = strdup(interp);
	}
}

int lx_thread_count(void) {
	pthread_mutex_lock(&reg);
	int n = 0;
	for (struct lx_thread *t = threads; t; t = t->next) n++;
	pthread_mutex_unlock(&reg);
	return n;
}

int lx_thread_snap(struct lx_tsnap *out, int max) {
	pthread_mutex_lock(&reg);
	int n = 0;
	for (struct lx_thread *t = threads; t && n < max; t = t->next, n++) {  // racy reads of sc: debugging only
		out[n].tid = t->tid;
		out[n].in_sys = t->in_sys;
		memcpy(out[n].sc, t->sc, sizeof out[n].sc);
	}
	pthread_mutex_unlock(&reg);
	return n;
}

struct lx_thread *lx_find_first_unblocked(uint64_t bit) {
	pthread_mutex_lock(&reg);
	struct lx_thread *t = threads;
	while (t && (t->blocked & bit)) t = t->next;
	pthread_mutex_unlock(&reg);
	return t;
}

void lx_threads_discard(uint64_t sigs) {  // drops these pending signals in every thread (stop / SIGCONT)
	pthread_mutex_lock(&reg);
	for (struct lx_thread *t = threads; t; t = t->next) atomic_fetch_and(&t->pending, ~sigs);
	pthread_mutex_unlock(&reg);
}

void lx_threads_kick(void) {  // every other thread comes out of guest code or its blocking call
	pthread_mutex_lock(&reg);
	for (struct lx_thread *t = threads; t; t = t->next)
		if (t != lx_self() && t->host) pthread_kill((pthread_t)t->host, SIGUSR2);
	pthread_mutex_unlock(&reg);
}

static void unregister(struct lx_thread *t) {
	pthread_mutex_lock(&reg);
	for (struct lx_thread **p = &threads; *p; p = &(*p)->next)
		if (*p == t) { *p = t->next; break; }
	pthread_mutex_unlock(&reg);
}

// ---- futex: one global lock and a waiter list. Correct (no lost wakeups: WAIT compares under the lock that
// WAKE takes); shortcut: O(waiters) per wake, fine until profiles say otherwise.
// Shared (non-FUTEX_PRIVATE) waits sleep in the host kernel instead (futex_wait_shared) and are listed only so
// lx_futex_kick and a private wake of the same address reach them (os: 1).
struct waiter { uint64_t addr; pthread_cond_t cv; int woken, os; struct waiter *next; };
static pthread_mutex_t fx = PTHREAD_MUTEX_INITIALIZER;
static struct waiter *waiters;

static int os_sync_ok(void) {
	if (__builtin_available(macOS 14.4, iOS 17.4, *)) return 1;
	return 0;
}

// Wakes up to n host-kernel waiters on a (this and other processes); returns how many (all past 64: counts 64).
static long os_wake(uint64_t a, long n) {
	long k = 0;
	if (n <= 0) return 0;
	if (__builtin_available(macOS 14.4, iOS 17.4, *)) {
		while (k < n && k < 64 && !os_sync_wake_by_address_any((void *)a, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED)) k++;
		if (k == 64 && n > 64) os_sync_wake_by_address_all((void *)a, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
	}
	return k;
}

static long futex_wait(uint32_t *a, uint32_t val, const struct timespec *abs_rt) {
	pthread_mutex_lock(&fx);
	if (atomic_load((_Atomic uint32_t *)a) != val) { pthread_mutex_unlock(&fx); return -11; }  // EAGAIN
	struct lx_thread *self = lx_self();
	struct waiter w = {.addr = (uint64_t)a, .woken = 0, .next = waiters};
	pthread_cond_init(&w.cv, NULL);
	waiters = &w;
	int rc = 0;
	while (!w.woken && !rc && !atomic_load(&lx_exiting) && !lx_signal_deliverable(self))
		rc = abs_rt ? pthread_cond_timedwait(&w.cv, &fx, abs_rt) : pthread_cond_wait(&w.cv, &fx);
	for (struct waiter **p = &waiters; *p; p = &(*p)->next)
		if (*p == &w) { *p = w.next; break; }
	pthread_mutex_unlock(&fx);
	pthread_cond_destroy(&w.cv);
	return w.woken ? 0 : rc == ETIMEDOUT ? -110 : rc ? -4 : -4;  // ETIMEDOUT / EINTR (exiting)
}

// Wakes up to n waiters on a; then moves up to n2 of the rest to a2 (requeue). Returns the number woken (+moved).
// shared (or a host-kernel waiter on a): also wakes host-kernel waiters; those are never requeued but woken
// (a spurious wakeup, which futex callers handle).
static long futex_wake(uint64_t a, long n, uint64_t a2, long n2, int shared) {
	long woke = 0, moved = 0;
	int os = 0;
	pthread_mutex_lock(&fx);
	for (struct waiter *w = waiters; w; w = w->next) {
		if (w->addr != a || w->woken) continue;
		if (w->os) { os = 1; continue; }
		if (woke < n) { w->woken = 1; pthread_cond_signal(&w->cv); woke++; }
		else if (a2 && moved < n2) { w->addr = a2; moved++; }
	}
	pthread_mutex_unlock(&fx);
	if (shared || os) woke += os_wake(a, a2 && os ? LONG_MAX : n - woke);
	return woke + moved;
}

void lx_futex_kick(void) {
	pthread_mutex_lock(&fx);
	for (struct waiter *w = waiters; w; w = w->next) {
		pthread_cond_signal(&w->cv);
		if (w->os)  // only listed where os_sync_ok
			if (__builtin_available(macOS 14.4, iOS 17.4, *)) os_sync_wake_by_address_all((void *)w->addr, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
	}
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

// Fallback before iOS 17.4 / macOS 14.4 (no shared wait-on-address): the wake never reaches this process's waiter
// list, so wait in slices, 1 ms growing to 20 ms; futex_wait rechecks the value each time (EAGAIN once it changed).
// shortcut: polling, up to 20 ms late for a cross-process wake; only where os_sync_wait_on_address is missing
static long futex_wait_poll(uint32_t *a, uint32_t val, const struct timespec *dl) {
	for (long ms = 1;; ms = ms < 20 ? ms * 2 : 20) {
		struct timespec sl;
		clock_gettime(CLOCK_REALTIME, &sl);
		long long ns = sl.tv_nsec + ms * 1000000LL;
		sl.tv_sec += ns / 1000000000LL;
		sl.tv_nsec = ns % 1000000000LL;
		int last = dl && (dl->tv_sec < sl.tv_sec || (dl->tv_sec == sl.tv_sec && dl->tv_nsec <= sl.tv_nsec));
		long v = futex_wait(a, val, last ? dl : &sl);
		if (v != -110 || last) return v;
	}
}

// A wait without FUTEX_PRIVATE_FLAG is on memory other processes may share (sem_open semaphores, pshared
// mutexes: Python multiprocessing), each mapping the same file, maybe at different addresses. The host kernel's
// shared wait-on-address keys on the memory, not the address, so a wake from any process reaches it [VERIFY on iOS:
// two extension processes mapping one file MAP_SHARED; proven on macOS CI by the semaphore ping-pong test].
// Sleeps in slices so a signal sent between the check and the wait (lx_futex_kick's wake missed) costs <= 50 ms.
static long futex_wait_shared(uint32_t *a, uint32_t val, const struct timespec *dl) {
	if (!os_sync_ok()) return futex_wait_poll(a, val, dl);
	struct lx_thread *self = lx_self();
	pthread_mutex_lock(&fx);
	if (atomic_load((_Atomic uint32_t *)a) != val) { pthread_mutex_unlock(&fx); return -11; }  // EAGAIN
	struct waiter w = {.addr = (uint64_t)a, .os = 1, .next = waiters};
	waiters = &w;
	pthread_mutex_unlock(&fx);
	long rc;
	for (;;) {
		if (atomic_load(&lx_exiting) || lx_signal_deliverable(self)) { rc = -4; break; }
		uint64_t ns = 50000000;
		if (dl) {
			struct timespec now;
			clock_gettime(CLOCK_REALTIME, &now);
			long long left = (dl->tv_sec - now.tv_sec) * 1000000000LL + (dl->tv_nsec - now.tv_nsec);
			if (left <= 0) { rc = -110; break; }
			if ((uint64_t)left < ns) ns = (uint64_t)left;
		}
		int k = -1;
		if (__builtin_available(macOS 14.4, iOS 17.4, *))
			k = os_sync_wait_on_address_with_timeout(a, val, 4, OS_SYNC_WAIT_ON_ADDRESS_SHARED, OS_CLOCK_MACH_ABSOLUTE_TIME, ns);
		if (k >= 0) { rc = 0; break; }  // woken, or the value changed
		if (errno != ETIMEDOUT && errno != EINTR) { rc = lx_err(errno); break; }
	}
	pthread_mutex_lock(&fx);
	for (struct waiter **p = &waiters; *p; p = &(*p)->next)
		if (*p == &w) { *p = w.next; break; }
	pthread_mutex_unlock(&fx);
	return rc;
}

static long sys_futex(struct lx_regs *r) {
	uint32_t *a = (uint32_t *)r->x[0];
	int op = (int)r->x[1] & 127, rt = (int)r->x[1] & 256, shared = !((int)r->x[1] & 128);
	struct timespec ts;
	switch (op) {
	case 0: case 9: {
		const struct timespec *dl = to_abs((const struct timespec *)r->x[3], op == 9, op == 9 && rt, &ts);
		return shared ? futex_wait_shared(a, (uint32_t)r->x[2], dl) : futex_wait(a, (uint32_t)r->x[2], dl);
	}
	case 1: case 10: return futex_wake((uint64_t)a, (long)(int)r->x[2], 0, 0, shared);
	case 3: return futex_wake((uint64_t)a, (long)(int)r->x[2], r->x[4], (long)r->x[3], shared);  // REQUEUE
	case 4:                                                                          // CMP_REQUEUE
		if (atomic_load((_Atomic uint32_t *)a) != (uint32_t)r->x[5]) return -11;
		return futex_wake((uint64_t)a, (long)(int)r->x[2], r->x[4], (long)r->x[3], shared);
	// shortcut: priority-inheritance futexes (LOCK_PI, UNLOCK_PI, TRYLOCK_PI, WAIT_REQUEUE_PI, CMP_REQUEUE_PI,
	// LOCK_PI2) answer EOPNOTSUPP, as a kernel built without PI support: musl's pthread_mutexattr_setprotocol then
	// reports ENOTSUP and callers fall back (libpulse asserts r == 0 || r == ENOTSUP; ENOSYS aborted phosh)
	case 6: case 7: case 8: case 11: case 12: case 13: return -95;
	}
	return -38;
}

// ---- clone ----
struct start { struct lx_regs regs; struct lx_thread *thr; };

static void *thread_main(void *p) {
	struct start *s = p;
	struct lx_regs r = s->regs;
	struct lx_thread *t = s->thr;
	pthread_setspecific(LX_IOS_TSD_SLOT, t);
	t->host = (void *)pthread_self();
	lx_signal_unblock_host();
	free(s);
	static __thread uint8_t altstk[32 << 10];
	stack_t as = {.ss_sp = altstk, .ss_size = sizeof altstk};
	sigaltstack(&as, NULL);
	jmp_buf jb;
	t->exit_jb = &jb;
	lx_set_kstack(t);
	if (!_setjmp(jb)) lxk_resume(&r);
	// Back on this host stack: the guest stack may be unmapped by the joiner as soon as the tid is cleared.
	pthread_setspecific(LX_IOS_TSD_SLOT, NULL);
	if (t->unmap_len) lx_vm_unmap(t->unmap_addr, t->unmap_len);  // musl __unmapself (detached threads)
	if (t->clear_child_tid) {
		atomic_store((_Atomic int32_t *)t->clear_child_tid, 0);
		futex_wake(t->clear_child_tid, 1, 0, 0, 0);
	}
	free(t);
	return NULL;
}

static long sys_clone(struct lx_regs *r) {
	uint64_t flags = r->x[0], newsp = r->x[1], ptid = r->x[2], tls = r->x[3], ctid = r->x[4];
	// CLONE_NEW{NS,CGROUP,UTS,IPC,USER,PID,NET}: no namespaces, EPERM as for an unprivileged process. Ignoring them
	// made bubblewrap believe it had a sandbox and hang (glycin's bwrap probe, gtk3-demo never mapped a window)
	if (flags & 0x7e020000) return -1;
	if (!(flags & CLONE_VM)) return lx_fork(r);  // shortcut: fork flags (SETTID, CLEARTID...) are not applied
	if ((flags & CLONE_VFORK) && !(flags & CLONE_THREAD)) return lx_vfork(r, newsp);
	if ((flags & (CLONE_VM | CLONE_THREAD)) != (CLONE_VM | CLONE_THREAD) || !newsp) return -38;  // vfork/posix_spawn: next
	struct lx_thread *parent = lx_self(), *t = calloc(1, sizeof *t);
	struct start *s = malloc(sizeof *s);
	if (!t || !s) { free(t); free(s); return -12; }
	lx_thread_entries(t);
	t->x18 = parent->x18;
	t->tp = flags & CLONE_SETTLS ? tls : parent->tp;
	t->tid = lk_alloc_pid(1);  // tids share the pid space (kernel server)
	t->blocked = parent->blocked;
	if (flags & CLONE_CHILD_CLEARTID) t->clear_child_tid = ctid;
	if (flags & CLONE_PARENT_SETTID) *(int32_t *)ptid = t->tid;
	if (flags & CLONE_CHILD_SETTID) *(int32_t *)ctid = t->tid;
	// Child: same registers, x0 = 0, sp = newsp. The stub pops guest x16/x30 from [sp] first, so push them where
	// the stub does (lx_stub_push below): Go's runtime·clone keeps m/g/fn at newsp-8..-32 across the child's svc.
	s->regs = *r;
	s->regs.x[0] = 0;
	uint64_t *top = (uint64_t *)(newsp - lx_stub_push(r));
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
	pthread_mutex_lock(&reg);
	t->next = threads->next;  // after main
	threads->next = t;
	pthread_mutex_unlock(&reg);
	return t->tid;
}

// Thread exit: CLONE_CHILD_CLEARTID handshake (musl's pthread_join waits on it), then end the host thread.
static void thread_exit(struct lx_thread *t) __attribute__((noreturn));
static void thread_exit(struct lx_thread *t) {
	unregister(t);
	_longjmp(*(jmp_buf *)t->exit_jb, 1);  // to thread_main, off the guest stack
}

void lxk_exit_main(int status) __attribute__((noreturn));
void lxk_set_status(int);

// Ends the whole guest. From the main thread: unwind to lxk_run. From another thread: record the status, make
// every thread leave at its next syscall (futex waiters are woken), end this one.
// shortcut: threads spinning in guest code without syscalls keep running until the host process ends.
void lx_exit_group(int status) {
	struct lx_thread *t = lx_self();
	if (t->vfork) lx_vfork_exit(t, status);  // a vfork child's exit ends only the child
	if (t == lx_main_thread) lxk_exit_main(status);
	if (!atomic_exchange(&lx_exiting, 1)) lxk_set_status(status);  // the first exit_group's status wins, as on Linux
	// Kick the main thread out of blocking calls until it is leaving: one KICK is lost if it lands between the main
	// thread's last lx_exiting check and its blocking host call (Go's os.Exit on another thread while m0 sleeps
	// in epoll_pwait: the process never ended and its parent waited forever).
	while (!atomic_load(&lx_main_leaving)) {
		lx_futex_kick();
		if (lx_main_thread->host) pthread_kill((pthread_t)lx_main_thread->host, SIGUSR2);
		usleep(5000);
	}
	thread_exit(t);
}

// The guest is ending on the main thread (exit_group / exit there, or after another thread's exit_group): make
// every other thread leave before the caller tears the process down. Linux kills them at once; here a thread that
// kept running would see its fds closed under it (Go: epoll_pwait EBADF, "netpoll failed") and the process half
// gone (kernel connection, status already reported). Futex waiters are woken, blocking host calls get KICK (EINTR).
// shortcut: a thread spinning in guest code without syscalls for > 0.5 s is left running into the teardown.
void lx_threads_stop(void) {
	atomic_store(&lx_exiting, 1);
	for (int i = 0; i < 50 && lx_thread_others(); i++) {
		lx_futex_kick();
		pthread_mutex_lock(&reg);  // registered = not past thread_exit's unregister, so its host thread is alive
		for (struct lx_thread *t = threads; t; t = t->next)
			if (t != lx_main_thread && t->host) pthread_kill((pthread_t)t->host, SIGUSR2);
		pthread_mutex_unlock(&reg);
		usleep(10000);
	}
}

// Every syscall checks this first: after exit_group from another thread, threads leave as they come in.
void lx_check_exiting(struct lx_thread *t) {
	if (!atomic_load(&lx_exiting)) return;
	if (t == lx_main_thread) lxk_exit_main(INT_MIN);  // status already recorded
	thread_exit(t);
}

long sys_thread(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	struct lx_thread *t = lx_self();
	switch (nr) {
	case 98: return sys_futex(r);
	case 220: return sys_clone(r);
	case 178: return t->vfork ? lx_getpid() : t->tid;
	case 96: t->clear_child_tid = r->x[0]; return t->tid;
	case 93:
		if (t->vfork) lx_vfork_exit(t, (int)r->x[0] & 0xff);
		if (t == lx_main_thread) lxk_exit_main((int)r->x[0] & 0xff);  // shortcut: main-thread exit ends the guest
		thread_exit(t);
	case 94: lx_exit_group((int)r->x[0] & 0xff);
	case 221: {  // execve in this process: load the new image and jump to it
		// shortcut: other threads are not killed; with more than one thread the old image is left mapped
		uint64_t entry, sp;
		extern char lx_exe_path[];
		char hp[1200], *path = strdup((const char *)r->x[0]);
		char **av = dupvec((char *const *)r->x[1]), **ev = dupvec((char *const *)r->x[2]);
		int e = exec_prepare(&path, &av, hp, sizeof hp);
		if (!e && t->vfork) {  // vfork child: the new image starts in a fresh process, the parent resumes
			e = (int)lx_vfork_exec(t, path, av, ev);
			free(av); free(ev); free(path);
			return e;
		}
		if (!e) {
			// past the point of no return: the old image goes, except the stack lxk is running on right now
			const struct lx_vma *stk = lx_vm_find(r->sp);
			if (lx_thread_count() == 1) lx_vm_reset(stk ? stk->start : 0, stk ? stk->end : 0);
			e = lx_load(path, av, ev, &entry, &sp);
			if (e) { LOG("[lxk] execve %s: load failed %d after teardown", path, e); lx_exit_group(-1000 - 11); }
		}
		free(av); free(ev);
		if (e) { free(path); return e; }
		strncpy(lx_exe_path, path, 1023);
		free(path);
		lx_fd_exec();
		lx_signal_exec();
		lx_timers_exec();
		t->tp = 0;
		t->in_sys = 0;
		lxk_enter(sp, entry);
	}
	}
	*handled = 0;
	return 0;
}
