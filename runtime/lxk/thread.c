// Threads (clone with CLONE_VM|CLONE_THREAD on a host pthread), futex, thread exit, thread names (execve: exec.c).
#include "lxk.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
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
#define CLONE_PIDFD 0x1000
#define CLONE_SIGHAND 0x800
#define CLONE_PARENT 0x8000
#define CLONE_DETACHED 0x400000
#define CLONE_CLEAR_SIGHAND 0x100000000ull
#define CLONE_NEW 0x7e020000  // NS, CGROUP, UTS, IPC, USER, PID, NET

_Atomic int lx_exiting;  // 1: the guest is ending, LX_EXECING: execve; threads leave at their next syscall
_Atomic int lx_main_leaving;
static _Atomic int leaving;   // threads past unregister that still touch guest memory (thread_main)
static _Atomic int last_exit; // exit(2) status of the last thread that called it: the process's, if all exit so

struct lx_thread *lx_self(void) { return pthread_getspecific(LX_IOS_TSD_SLOT); }
#ifdef LX_LOCKCHECK
struct lx_locks *lx_locks(void) { static __thread struct lx_locks l; return &l; }
#endif

// Registry of live threads (for tgkill). Main thread is first.
static pthread_mutex_t reg = PTHREAD_MUTEX_INITIALIZER;
static struct lx_thread *threads;
static pthread_cond_t gone = PTHREAD_COND_INITIALIZER;  // a thread unregistered

void lx_thread_init(struct lx_thread *t) {
	t->tid = lx_pid;
	atomic_store(&lx_exiting, 0);
	atomic_store(&lx_main_leaving, 0);
	atomic_store(&leaving, 0);
	atomic_store(&last_exit, 0);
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

// The host thread of guest thread tid, as a port: that thread may end at any time, and its struct with it. 0: it is
// still starting, -1: there is none
long lx_thread_port(int tid) {
	pthread_mutex_lock(&reg);
	struct lx_thread *t = threads;
	while (t && t->tid != tid) t = t->next;
	long p = !t ? -1 : t->host ? (long)pthread_mach_thread_np((pthread_t)t->host) : 0;
	pthread_mutex_unlock(&reg);
	return p;
}

// A thread leaves the list before its host thread ends, so while it is in there pthread_kill may name it (libpthread
// aborts the process over one that is gone)
void lx_thread_poke(struct lx_thread *t) {
	pthread_mutex_lock(&reg);
	struct lx_thread *i = threads;
	while (i && i != t) i = i->next;
	if (i && i->host) pthread_kill((pthread_t)i->host, SIGUSR2);
	pthread_mutex_unlock(&reg);
}

// Who looked a thread up (tgkill, a timer) may still hold its struct when it ends: that is kept until this many more
// threads have ended
static void retire(struct lx_thread *t) {
	static struct lx_thread *old[128];
	static unsigned n;
	pthread_mutex_lock(&reg);
	struct lx_thread *out = old[n % 128];
	old[n++ % 128] = t;
	pthread_mutex_unlock(&reg);
	free(out);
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
	while (t && (t->blocked & bit || t->vfork)) t = t->next;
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

// KICK again for threads that have a signal to take (stops: or a stop to park for). Returns how many there were.
int lx_threads_rekick(int stops) {
	int n = 0;
	pthread_mutex_lock(&reg);
	for (struct lx_thread *t = threads; t; t = t->next)
		if (t->host && lx_signal_untaken(t, stops)) { pthread_kill((pthread_t)t->host, SIGUSR2); n++; }
	pthread_mutex_unlock(&reg);
	return n;
}

// seccomp's TSYNC. set NULL: the id of a thread whose filters are not among those from `base` on, 0 if there is none;
// else every thread gets `set`
int lx_threads_filter(struct lx_thread *self, const struct lx_filter *base, struct lx_filter *set,
                      int (*fits)(const struct lx_filter *, const struct lx_filter *)) {
	int bad = 0;
	pthread_mutex_lock(&reg);
	for (struct lx_thread *t = threads; t && !bad; t = t->next) {
		if (t == self) continue;
		if (!set) { if (t->seccomp == 1 || !fits(base, atomic_load(&t->filter))) bad = t->tid; continue; }
		atomic_store(&t->filter, set);
		t->seccomp = 2;
		t->sched.prctl |= self->sched.prctl & 4;  // misc.c P_NNP
	}
	pthread_mutex_unlock(&reg);
	return bad;
}

static void unregister(struct lx_thread *t) {
	pthread_mutex_lock(&reg);
	for (struct lx_thread **p = &threads; *p; p = &(*p)->next)
		if (*p == t) { *p = t->next; break; }
	pthread_cond_broadcast(&gone);
	pthread_mutex_unlock(&reg);
}

// ---- futex: one global lock and a waiter list. Correct (no lost wakeups: WAIT compares under the lock that
// WAKE takes); shortcut: O(waiters) per wake, fine until profiles say otherwise.
// Shared (non-FUTEX_PRIVATE) waits sleep in the host kernel instead (futex_wait_shared) and are listed only so
// lx_futex_kick and a private wake of the same address reach them (os: 1).
struct waiter { uint64_t addr; pthread_cond_t cv; int woken, os, pi; uint32_t bits; uint64_t due; struct waiter *next; };  // due: wall ns, 0 none
static pthread_mutex_t fx = PTHREAD_MUTEX_INITIALIZER;
static struct waiter *waiters;

static int os_sync_ok(void) {
	if (__builtin_available(macOS 14.4, iOS 17.4, *)) return 1;
	return 0;
}

// Wakes up to n host-kernel waiters on a (this and other processes); returns how many (all past 64: counts 64). Darwin says
// "woken" again and again until the thread has run, so no more than sleep are counted. shortcut: those on a futex at the
// same place in another page count too, and one that has not run by the next call is counted twice
static long os_wake(uint64_t a, long n) {
	long k = 0;
	if (n <= 0) return 0;
	atomic_thread_fence(memory_order_seq_cst);  // after the guest's write to the futex
	_Atomic uint32_t *sl = lx_futex_sleepers(a);
	long c = sl ? atomic_load(sl) : n;
	if (n > c) n = c ? c : 1;
	if (__builtin_available(macOS 14.4, iOS 17.4, *)) {
		while (k < n && k < 64 && !os_sync_wake_by_address_any((void *)a, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED)) k++;
		if (k == 64 && n > 64) os_sync_wake_by_address_all((void *)a, 4, OS_SYNC_WAKE_BY_ADDRESS_SHARED);
	}
	return k;
}

enum { ANY = 0xffffffff };  // FUTEX_BITSET_MATCH_ANY
// Timeouts, on time: Darwin ends condition waits tens of ms late to batch them. One strict timer for the nearest; the
// waits keep their own timeout as well. Under fx
static dispatch_source_t due_timer;
static uint64_t due_next;  // wall ns, 0: not set
static void due_set(uint64_t at) {
	uint64_t now = clock_gettime_nsec_np(CLOCK_REALTIME);
	due_next = at;
	dispatch_source_set_timer(due_timer, dispatch_time(DISPATCH_TIME_NOW, at > now ? (int64_t)(at - now) : 0), DISPATCH_TIME_FOREVER, 0);
}
static void due_fired(void *arg) {
	pthread_mutex_lock(&fx);
	uint64_t now = clock_gettime_nsec_np(CLOCK_REALTIME), next = 0;
	for (struct waiter *w = waiters; w; w = w->next) {
		if (!w->due) continue;
		if (w->due <= now) pthread_cond_signal(&w->cv);
		else if (!next || w->due < next) next = w->due;
	}
	due_next = 0;
	if (next) due_set(next);
	pthread_mutex_unlock(&fx);
}
static void due_add(struct waiter *w, const struct timespec *at) {
	uint64_t t = (uint64_t)at->tv_sec * 1000000000u + (uint64_t)at->tv_nsec;
	if (at->tv_sec < 0 || t > clock_gettime_nsec_np(CLOCK_REALTIME) + 2000000000u) return;  // longer ones: a little late does not show
	if (!due_timer) {
		due_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, DISPATCH_TIMER_STRICT, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
		if (!due_timer) return;
		dispatch_source_set_event_handler_f(due_timer, due_fired);
		dispatch_activate(due_timer);
	}
	w->due = t;
	if (!due_next || t < due_next) due_set(t);
}

static atomic_int npi;  // waits for priority-inheritance futexes

static long futex_wait(uint32_t *a, uint32_t val, const struct timespec *abs_rt, uint32_t bits, int pi) {
	(void)atomic_load_explicit((_Atomic uint32_t *)a, memory_order_relaxed);  // EFAULT before the lock is held
	pthread_mutex_lock(&fx);
	if (atomic_load((_Atomic uint32_t *)a) != val) { pthread_mutex_unlock(&fx); return -11; }  // EAGAIN
	struct lx_thread *self = lx_self();
	struct waiter w = {.addr = (uint64_t)a, .bits = bits, .pi = pi, .next = waiters};
	pthread_cond_init(&w.cv, NULL);
	waiters = &w;
	int rc = 0;
	if (abs_rt) due_add(&w, abs_rt);
	while (!w.woken && !rc && !atomic_load(&lx_exiting) && !lx_signal_deliverable(self)) {
		rc = abs_rt ? pthread_cond_timedwait(&w.cv, &fx, abs_rt) : pthread_cond_wait(&w.cv, &fx);
		if (!rc && w.due && w.due <= clock_gettime_nsec_np(CLOCK_REALTIME)) rc = ETIMEDOUT;  // (woken goes first below)
	}
	for (struct waiter **p = &waiters; *p; p = &(*p)->next)
		if (*p == &w) { *p = w.next; break; }
	pthread_mutex_unlock(&fx);
	pthread_cond_destroy(&w.cv);
	return w.woken ? 0 : rc == ETIMEDOUT ? -110 : rc ? -4 : -4;  // ETIMEDOUT / EINTR (exiting)
}

// Wakes up to n waiters on a; then moves up to n2 of the rest to a2 (requeue). Returns the number woken (+moved).
// shared (or a host-kernel waiter on a): also wakes host-kernel waiters; those are never requeued but woken
// (a spurious wakeup, which futex callers handle).
static long futex_wake(uint64_t a, long n, uint64_t a2, long n2, int shared, uint32_t bits) {
	long woke = 0, moved = 0;
	int os = 0;
	pthread_mutex_lock(&fx);
	for (struct waiter *w = waiters; w; w = w->next) {
		if (w->addr != a || w->woken || !(w->bits & bits)) continue;
		if (w->os) { os = 1; continue; }
		if (woke < n) { w->woken = 1; pthread_cond_signal(&w->cv); woke++; }
		else if (a2 && moved < n2) { w->addr = a2; moved++; }
	}
	pthread_mutex_unlock(&fx);
	// the host does not know the bits: all of them look then
	if (shared || os) woke += os_wake(a, (a2 && os) || bits != ANY ? LONG_MAX : n - woke);
	return woke + moved;
}

void lx_futex_kick(void) {  // whatever it is for (a signal, exit_group, execve) ends a stop's wait too
	lx_park_wake();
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
	if (t->tv_sec > 4000000000) return NULL;  // for ever, and no overflow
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
static long futex_wait_poll(uint32_t *a, uint32_t val, const struct timespec *dl, uint32_t bits, int pi) {
	for (long ms = 1;; ms = ms < 20 ? ms * 2 : 20) {
		struct timespec sl;
		clock_gettime(CLOCK_REALTIME, &sl);
		long long ns = sl.tv_nsec + ms * 1000000LL;
		sl.tv_sec += ns / 1000000000LL;
		sl.tv_nsec = ns % 1000000000LL;
		int last = dl && (dl->tv_sec < sl.tv_sec || (dl->tv_sec == sl.tv_sec && dl->tv_nsec <= sl.tv_nsec));
		long v = futex_wait(a, val, last ? dl : &sl, bits, pi);
		if (v != -110 || last) return v;
	}
}

// A wait without FUTEX_PRIVATE_FLAG is on memory other processes may share (sem_open semaphores, pshared
// mutexes: Python multiprocessing), each mapping the same file, maybe at different addresses. The host kernel's
// shared wait-on-address keys on the memory, not the address, so a wake from any process reaches it [VERIFY on iOS:
// two extension processes mapping one file MAP_SHARED; proven on macOS CI by the semaphore ping-pong test].
// Sleeps in slices so a signal sent between the check and the wait (lx_futex_kick's wake missed) costs <= 50 ms.
static long futex_wait_shared(uint32_t *a, uint32_t val, const struct timespec *dl, uint32_t bits, int pi) {
	if (!os_sync_ok()) return futex_wait_poll(a, val, dl, bits, pi);
	struct lx_thread *self = lx_self();
	(void)atomic_load_explicit((_Atomic uint32_t *)a, memory_order_relaxed);
	pthread_mutex_lock(&fx);
	if (atomic_load((_Atomic uint32_t *)a) != val) { pthread_mutex_unlock(&fx); return -11; }  // EAGAIN
	struct waiter w = {.addr = (uint64_t)a, .os = 1, .bits = bits, .pi = pi, .next = waiters};
	waiters = &w;
	pthread_mutex_unlock(&fx);
	_Atomic uint32_t *sl = lx_futex_sleepers((uint64_t)a);
	if (sl) atomic_fetch_add(sl, 1);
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
	if (sl) atomic_fetch_sub(sl, 1);
	pthread_mutex_lock(&fx);
	for (struct waiter **p = &waiters; *p; p = &(*p)->next)
		if (*p == &w) { *p = w.next; break; }
	pthread_mutex_unlock(&fx);
	return rc;
}

// Priority-inheritance futexes: the word is the owner's tid, with FUTEX_WAITERS if its unlock has to come here and
// FUTEX_OWNER_DIED. shortcut: nobody's priority is raised, and an unlock wakes one to compete for it (Linux hands it over)
enum { PI_TID = 0x3fffffff, PI_DIED = 0x40000000 };
#define PI_WAITERS 0x80000000u

static uint32_t own_tid(void) { struct lx_thread *t = lx_self(); return (uint32_t)(t->vfork ? lx_getpid() : t->tid); }

static long pi_lock(uint32_t *g, const struct timespec *dl, int try, int shared) {
	_Atomic uint32_t *a = (_Atomic uint32_t *)g;
	uint32_t me = own_tid(), waited = 0, v = atomic_load(a);
	for (;;) {
		if (!(v & PI_TID)) {
			// who has waited cannot know whether others still do: its unlock has to look
			if (atomic_compare_exchange_weak(a, &v, me | (v & ~(uint32_t)PI_TID) | waited)) return 0;
			continue;
		}
		if ((v & PI_TID) == me) return -35;  // EDEADLK
		// shortcut: a dead owner in another process goes unnoticed, unless the futex is robust
		if (!shared && !lx_find_thread((int)(v & PI_TID))) {
			uint32_t was = v;
			if ((v = atomic_load(a)) == was) return -3;  // ESRCH
			continue;
		}
		if (try) return -11;
		if (!(v & PI_WAITERS) && !atomic_compare_exchange_weak(a, &v, v | PI_WAITERS)) continue;
		atomic_fetch_add(&npi, 1);
		long r = (shared ? futex_wait_shared : futex_wait)(g, v | PI_WAITERS, dl, ANY, 1);
		atomic_fetch_sub(&npi, 1);
		if (r == -110 || r == -4) return r;
		waited = PI_WAITERS;
		v = atomic_load(a);
	}
}

static long pi_unlock(uint32_t *g, int shared) {
	_Atomic uint32_t *a = (_Atomic uint32_t *)g;
	uint32_t me = own_tid(), v = atomic_load(a);
	do if ((v & PI_TID) != me) return -1;
	while (!atomic_compare_exchange_weak(a, &v, 0));
	if (v & PI_WAITERS) futex_wake((uint64_t)g, 1, 0, 0, shared, ANY);
	return 0;
}

// Thread tid ends and holds some that others in this process wait for: the next owner finds FUTEX_OWNER_DIED
static void pi_orphans(int tid) {
	while (atomic_load(&npi)) {
		uint64_t a = 0;
		uint32_t v = 0;
		pthread_mutex_lock(&fx);
		for (struct waiter *w = waiters; w && !a; w = w->next)
			if (w->pi && !w->woken && lx_vm_prot(w->addr) > 0 && lx_vm_prot(w->addr) & 2 &&
			    ((v = atomic_load((_Atomic uint32_t *)w->addr)) & PI_TID) == (uint32_t)tid) a = w->addr;
		pthread_mutex_unlock(&fx);
		if (!a) return;
		if (atomic_compare_exchange_strong((_Atomic uint32_t *)a, &v, (v & PI_WAITERS) | PI_DIED)) futex_wake(a, 1, 0, 0, 1, ANY);
	}
}

// FUTEX_WAKE_OP: *b changes as `how` says; wakes n waiters of a, and n2 of b if b's old value compares true
static long wake_op(uint64_t a, long n, long n2, uint32_t *b, uint32_t how, int shared) {
	int op = how >> 28 & 7, cmp = how >> 24 & 15, arg = (int32_t)(how << 8) >> 20, with = (int32_t)(how << 20) >> 20;
	if (how >> 31) arg = (int)(1u << (arg & 31));
	uint32_t old = atomic_load((_Atomic uint32_t *)b), v = (uint32_t)arg, new;
	if (op > 4 || cmp > 5) return -38;
	do new = op == 0 ? v : op == 1 ? old + v : op == 2 ? old | v : op == 3 ? old & ~v : old ^ v;
	while (!atomic_compare_exchange_weak((_Atomic uint32_t *)b, &old, new));
	int o = (int)old, yes = cmp == 0 ? o == with : cmp == 1 ? o != with : cmp == 2 ? o < with : cmp == 3 ? o <= with : cmp == 4 ? o > with : o >= with;
	long r = futex_wake(a, n, 0, 0, shared, ANY);
	return yes ? r + futex_wake((uint64_t)b, n2, 0, 0, shared, ANY) : r;
}

static long sys_futex(struct lx_regs *r) {
	uint32_t *a = (uint32_t *)r->x[0], *b = (uint32_t *)r->x[4], val = (uint32_t)r->x[2], v3 = (uint32_t)r->x[5];
	int op = (int)r->x[1] & 127, rt = ((int)r->x[1] & 256) || op == 6, shared = !((int)r->x[1] & 128);
	long n = (int)val > 0 ? (int)val : 1, n2 = (int)r->x[3];  // to wake: at least one
	int timed = op == 0 || op == 6 || op == 9 || op == 11 || op == 13, two = op == 3 || op == 4 || op == 5 || op == 11 || op == 12;
	struct timespec ts;
	const struct timespec *dl = timed ? (const struct timespec *)r->x[3] : NULL;
	if ((uint64_t)a & 3 || (two && (uint64_t)b & 3)) return -22;
	if (dl && (dl->tv_sec < 0 || (uint64_t)dl->tv_nsec >= 1000000000)) return -22;
	dl = to_abs(dl, op != 0, rt, &ts);
	switch (op) {
	case 0: case 9:
		if (op == 0) v3 = ANY;
		if (!v3) return -22;
		if (op == 0 && dl) {  // relative: a restart after a stop keeps the deadline
			struct lx_thread *t = lx_self();
			if (t->restarted == 98) ts = t->deadline;
			else t->deadline = ts;
		}
		return (shared ? futex_wait_shared : futex_wait)(a, val, dl, v3, 0);
	case 1: return futex_wake((uint64_t)a, n, 0, 0, shared, ANY);
	case 10: return v3 ? futex_wake((uint64_t)a, n, 0, 0, shared, v3) : -22;
	case 4: if (atomic_load((_Atomic uint32_t *)a) != v3) return -11;  // CMP_REQUEUE
	/* fall through */
	case 3: return futex_wake((uint64_t)a, (int)val, (uint64_t)b, n2, shared, ANY);  // REQUEUE
	case 5: return wake_op((uint64_t)a, n, n2, b, v3, shared);
	case 6: case 13: return pi_lock(a, dl, 0, shared);
	case 7: return pi_unlock(a, shared);
	case 8: return pi_lock(a, NULL, 1, shared);
	case 11: {  // WAIT_REQUEUE_PI: until CMP_REQUEUE_PI wakes it, then b is taken
		if (a == b) return -22;
		long v = (shared ? futex_wait_shared : futex_wait)(a, val, dl, ANY, 0);
		if (!v && (v = pi_lock(b, dl, 0, shared)) == -4) v = -11;  // cannot be made again
		return v;
	}
	case 12:  // CMP_REQUEUE_PI. shortcut: all are woken and queue up for b themselves
		if (a == b || val != 1 || n2 < 0) return -22;
		if (atomic_load((_Atomic uint32_t *)a) != v3) return -11;
		return futex_wake((uint64_t)a, 1 + n2, 0, 0, shared, ANY);
	}
	return -38;
}

// A thread that goes away (exit, execve) while it holds robust futexes: each is marked FUTEX_OWNER_DIED and a
// waiter woken. head: {next, long futex_offset, pending}; bit 0 of an entry marks a PI futex.
static void robust_one(uint64_t a, int tid) {
	if (a & 3 || !(lx_vm_prot(a) > 0 && lx_vm_prot(a) & 2)) return;
	_Atomic uint32_t *f = (_Atomic uint32_t *)a;
	uint32_t v = atomic_load(f);
	while ((v & 0x3fffffff) == (uint32_t)tid)
		if (atomic_compare_exchange_weak(f, &v, (v & 0x80000000u) | 0x40000000u)) {
			if (v & 0x80000000u) futex_wake(a, 1, 0, 0, 1, ANY);
			break;
		}
}

void lx_robust_release(struct lx_thread *t) {
	pi_orphans(t->tid);
	uint64_t head = t->robust;
	t->robust = 0;
	if (!head || head & 7 || lx_vm_prot(head) < 0 || lx_vm_prot(head + 16) < 0) return;
	const uint64_t *h = (const uint64_t *)head;
	uint64_t off = h[1], pending = h[2] & ~1ull, e = h[0] & ~1ull;
	for (int n = 0; e && e != head && n < 2048; n++) {
		if (e & 7 || lx_vm_prot(e) < 0) break;
		uint64_t next = *(const uint64_t *)e & ~1ull;
		if (e != pending) robust_one(e + off, t->tid);
		e = next;
	}
	if (pending) robust_one(pending + off, t->tid);
}

// The thread's end as joiners see it: CLONE_CHILD_CLEARTID (musl's pthread_join waits on it).
static void clear_tid(struct lx_thread *t) {
	if (!t->clear_child_tid || !(lx_vm_prot(t->clear_child_tid) > 0 && lx_vm_prot(t->clear_child_tid) & 2)) return;
	atomic_store((_Atomic int32_t *)t->clear_child_tid, 0);
	futex_wake(t->clear_child_tid, 1, 0, 0, 0, ANY);
}

// ---- thread names: the main thread's is the process's (proc.c), others keep their own ----
int lx_thread_comm(int tid, char out[16]) {
	struct lx_thread *m = lx_main_thread;
	if (tid == m->tid) { snprintf(out, 16, "%s", lx_proc_comm()); return 0; }
	pthread_mutex_lock(&reg);
	struct lx_thread *t = threads;
	while (t && t->tid != tid) t = t->next;
	if (t) memcpy(out, t->comm, 16);
	pthread_mutex_unlock(&reg);
	return t ? 0 : -3;
}

int lx_thread_set_comm(int tid, const char *name) {
	if (tid == lx_main_thread->tid) { lx_proc_set_comm(name); return 0; }
	pthread_mutex_lock(&reg);
	struct lx_thread *t = threads;
	while (t && t->tid != tid) t = t->next;
	if (t) snprintf(t->comm, sizeof t->comm, "%.15s", name);
	pthread_mutex_unlock(&reg);
	return t ? 0 : -3;
}

// ---- clone ----
struct start { struct lx_regs regs; struct lx_thread *thr; };

static void *thread_main(void *p) {
	struct start *s = p;
	static __thread struct { struct lx_regs r; uint8_t q[512]; } f;  // a tracer sees q0-q31 too
	f.r = s->regs;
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
	if (!_setjmp(jb)) {
		if (t->pt) lx_pt_first_stop(t, &f.r);
		lxk_resume(&f.r);
	}
	// Back on this host stack: the guest stack may be unmapped by the joiner as soon as the tid is cleared.
	pthread_setspecific(LX_IOS_TSD_SLOT, NULL);
	if (t->unmap_len) lx_vm_unmap(t->unmap_addr, t->unmap_len);  // musl __unmapself (detached threads)
	clear_tid(t);
	retire(t);
	atomic_fetch_sub(&leaving, 1);
	return NULL;
}

static long do_clone(struct lx_regs *r, const struct lx_clone *c) {
	uint64_t flags = c->flags, newsp = c->stack, ptid = c->ptid, tls = c->tls, ctid = c->ctid;
	// no namespaces: EPERM as for an unprivileged process. Ignoring them made bubblewrap believe it had a sandbox and
	// hang (glycin's bwrap probe, gtk3-demo never mapped a window)
	if (flags & CLONE_NEW) return -1;
	if ((flags & CLONE_THREAD && !(flags & CLONE_SIGHAND)) || (flags & CLONE_SIGHAND && !(flags & CLONE_VM)) ||
	    (flags & CLONE_PIDFD && flags & (CLONE_THREAD | CLONE_DETACHED)) ||
	    (flags & CLONE_SIGHAND && flags & CLONE_CLEAR_SIGHAND)) return -22;
	if (!(flags & CLONE_VM)) return lx_fork(r, c);
	if ((flags & CLONE_VFORK) && !(flags & CLONE_THREAD)) return lx_vfork(r, c);
	if (!(flags & CLONE_THREAD)) return -22;  // shortcut: no processes that share memory but do not wait (vfork)
	if (!newsp) return -38;
	struct lx_thread *parent = lx_self(), *t = calloc(1, sizeof *t);
	struct start *s = malloc(sizeof *s);
	if (!t || !s) { free(t); free(s); return -12; }
	lx_thread_entries(t);
	t->x18 = parent->x18;
	t->tp = flags & CLONE_SETTLS ? tls : parent->tp;
	t->tid = lk_alloc_pid(1, 0);  // tids share the pid space (kernel server)
	t->blocked = parent->blocked;
	t->sched = parent->sched;
	t->seccomp = parent->seccomp;
	atomic_store(&t->filter, atomic_load(&parent->filter));
	if (parent == lx_main_thread) snprintf(t->comm, sizeof t->comm, "%s", lx_proc_comm());
	else memcpy(t->comm, parent->comm, sizeof t->comm);
	if (flags & CLONE_CHILD_CLEARTID) t->clear_child_tid = ctid;
	if (flags & CLONE_PARENT_SETTID) lx_copy((void *)ptid, &t->tid, 4);  // (Linux, too, does not mind a bad address)
	if (flags & CLONE_CHILD_SETTID) lx_copy((void *)ctid, &t->tid, 4);
	// Child: same registers, x0 = 0, sp = newsp. The stub pops guest x16/x30 from [sp] first, so push them where
	// the stub does (lx_stub_push below): Go's runtime·clone keeps m/g/fn at newsp-8..-32 across the child's svc.
	s->regs = *r;
	s->regs.x[0] = 0;
	uint64_t *top = (uint64_t *)(newsp - lx_stub_push(r));
	if (lx_copy(top, (uint64_t[]){r->x[16], r->x[30]}, 16)) { free(s); free(t); return -14; }
	s->regs.sp = (uint64_t)top;
	s->thr = t;
	pthread_t th;
	pthread_attr_t at;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	int tid = t->tid;
	if (parent->pt) t->pt = lx_pt_child(parent, tid, 3);
	int followed = t->pt != NULL;
	pthread_mutex_lock(&reg);  // registered before it runs: a short thread unregisters and frees t at once
	t->next = threads->next;  // after main
	threads->next = t;
	pthread_mutex_unlock(&reg);
	int e = pthread_create(&th, &at, thread_main, s);
	pthread_attr_destroy(&at);
	if (e) { unregister(t); free(s); lx_pt_free(t->pt); free(t); return -11; }
	if (followed) lx_pt_forked(parent, r, 3, tid);
	return tid;
}

static long sys_clone(struct lx_regs *r) {  // clone(flags, newsp, parent_tid, tls, child_tid)
	uint64_t f = (uint32_t)r->x[0];
	struct lx_clone c = {f & ~0xffull, r->x[1], r->x[2], r->x[4], r->x[3], r->x[2], (int)(f & 0xff)};
	if (f & CLONE_PIDFD && f & CLONE_PARENT_SETTID) return -22;  // the pidfd goes where the parent tid would
	return do_clone(r, &c);
}

static long sys_clone3(struct lx_regs *r) {  // clone3(struct clone_args *, size)
	struct { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; } a = {0};
	const uint8_t *g = (const uint8_t *)r->x[0];
	uint64_t size = r->x[1];
	if (size < 64) return -22;
	if (size > 4096) return -7;
	if (!g) return -14;
	for (uint64_t i = sizeof a; i < size; i++) if (g[i]) return -7;  // E2BIG: fields we do not know
	memcpy(&a, g, size < sizeof a ? size : sizeof a);
	// CLONE_INTO_CGROUP and newer flags: as a kernel without them
	if (a.flags & ~(0xffffff00ull | CLONE_CLEAR_SIGHAND) || a.flags & CLONE_DETACHED || a.exit_signal > 64 ||
	    !a.stack != !a.stack_size || (a.flags & (CLONE_THREAD | CLONE_PARENT) && a.exit_signal)) return -22;
	if (a.set_tid || a.set_tid_size) return -1;
	struct lx_clone c = {a.flags, a.stack ? a.stack + a.stack_size : 0, a.parent_tid, a.child_tid, a.tls, a.pidfd,
	                     (int)a.exit_signal};
	return do_clone(r, &c);
}

// Ends a thread other than the main one: off the guest stack, then thread_main finishes.
static void thread_exit(struct lx_thread *t) __attribute__((noreturn));
static void thread_exit(struct lx_thread *t) {
	t->in_sys = 2;
	lx_robust_release(t);
	if (t->pt && !atomic_load(&lx_exiting)) lx_pt_thread_gone(t, atomic_load(&last_exit));  // (else the process's end tells)
	atomic_fetch_add(&leaving, 1);
	unregister(t);
	lx_pt_free(t->pt);  // (now that no other thread looks at it)
	t->pt = NULL;
	lx_signal_thread_gone(t);
	_longjmp(*(jmp_buf *)t->exit_jb, 1);  // to thread_main
}

void lxk_exit_main(int status) __attribute__((noreturn));
void lxk_set_status(int);

// Brings the main thread to its next lx_check_exiting: futex waiters and blocking host calls wake up, guest code
// is left (signal.c).
void lx_kick_main(void) {
	lx_futex_kick();
	if (lx_main_thread->host) pthread_kill((pthread_t)lx_main_thread->host, SIGUSR2);
}

// Ends the whole guest. From the main thread: unwind to lxk_run. From another thread: record the status, make
// every thread leave (at its next syscall, or out of guest code on a KICK), end this one.
void lx_exit_group(int status) {
	struct lx_thread *t = lx_self();
	if (t->vfork) lx_vfork_exit(t, status);  // a vfork child's exit ends only the child
	if (t == lx_main_thread) lxk_exit_main(status);
	int running = 0;
	if (atomic_compare_exchange_strong(&lx_exiting, &running, 1)) lxk_set_status(status);  // the first wins, as on Linux
	// Kick the main thread out of blocking calls until it is leaving: one KICK is lost if it lands between the main
	// thread's last lx_exiting check and its blocking host call (Go's os.Exit on another thread while m0 sleeps
	// in epoll_pwait: the process never ended and its parent waited forever).
	while (atomic_load(&lx_exiting) == 1 && !atomic_load(&lx_main_leaving)) {
		lx_kick_main();
		usleep(5000);
	}
	thread_exit(t);
}

// Waits until the main thread is the only one (the others saw lx_exiting), rounds of 10 ms at most. Linux kills
// them at once; here each leaves at a syscall or on a KICK: futex waiters are woken, blocking host calls get EINTR.
int lx_threads_join(int rounds) {
	for (int i = 0; lx_thread_others() || atomic_load(&leaving); i++) {
		if (i == rounds) return -1;
		lx_futex_kick();
		pthread_mutex_lock(&reg);  // registered = not past thread_exit's unregister, so its host thread is alive
		for (struct lx_thread *t = threads; t; t = t->next)
			if (t != lx_main_thread && t->host) pthread_kill((pthread_t)t->host, SIGUSR2);
		pthread_mutex_unlock(&reg);
		usleep(i < 10 ? 1000 : 10000);
	}
	return 0;
}

// The guest is ending on the main thread (exit_group / exit there, or after another thread's exit_group): make
// every other thread leave before the caller tears the process down. A thread that kept running would see its fds
// closed under it (Go: epoll_pwait EBADF, "netpoll failed") and the process half gone (kernel connection, status
// already reported).
// shortcut: a thread stuck in a host call that a KICK does not end for 0.5 s is left running into the teardown.
void lx_threads_stop(void) {
	atomic_store(&lx_exiting, 1);
	lx_threads_join(60);
	lx_robust_release(lx_main_thread);
}

// Every syscall checks this first: after exit_group or execve on another thread, threads leave as they come in.
// (A vfork child is another process to the guest: it goes on until its own exec or exit.)
void lx_check_exiting(struct lx_thread *t) {
	int x = atomic_load(&lx_exiting);
	if (!x || t->vfork) return;
	if (t != lx_main_thread) thread_exit(t);
	if (x == LX_EXECING) lx_exec_take(t);
	lxk_exit_main(INT_MIN);  // status already recorded
}

// Where a KICK sends a thread it finds in guest code while the guest ends or execs: a loop without syscalls would
// not get to lx_check_exiting by itself. Runs on the thread's lxk stack.
void lx_thread_leave(void) {
	struct lx_thread *t = lx_self();
	t->in_sys = 2;
	lx_check_exiting(t);
	abort();
}

// exit(2) of the main thread while others go on: only the thread ends. The host thread stays (it carries the
// process: exit, or another thread's execve) and takes no more signals; the last thread's status is the process's.
static void main_thread_exit(struct lx_thread *t, int status) __attribute__((noreturn));
static void main_thread_exit(struct lx_thread *t, int status) {
	atomic_store(&last_exit, status);
	if (lx_thread_others()) {
		lx_robust_release(t);
		clear_tid(t);
		t->clear_child_tid = 0;
		t->blocked = ~0ull;
		lx_signal_retarget(t, ~0ull);
		for (;;) {
			lx_check_exiting(t);
			pthread_mutex_lock(&reg);
			int alone = !threads->next;
			if (!alone) {
				struct timespec ts;
				clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_nsec += 20000000;
				if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
				pthread_cond_timedwait(&gone, &reg, &ts);
			}
			pthread_mutex_unlock(&reg);
			if (alone) break;
		}
		lx_check_exiting(t);
	}
	lxk_exit_main(atomic_load(&last_exit));
}

long sys_thread(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	struct lx_thread *t = lx_self();
	switch (nr) {
	case 98: return sys_futex(r);
	case 220: return sys_clone(r);
	case 435: return sys_clone3(r);
	case 178: return own_tid();
	case 96: t->clear_child_tid = r->x[0]; return t->tid;
	case 99:  // set_robust_list(head, len)
		if (r->x[1] != 24) return -22;
		if (!t->vfork) t->robust = r->x[0];
		return 0;
	case 93:
		if (t->vfork) lx_vfork_exit(t, (int)r->x[0] & 0xff);
		if (t == lx_main_thread) main_thread_exit(t, (int)r->x[0] & 0xff);
		atomic_store(&last_exit, (int)r->x[0] & 0xff);
		thread_exit(t);
	case 94: lx_exit_group((int)r->x[0] & 0xff);
	case 221:  // execve
		if (!r->x[0]) return -14;
		return lx_execve((const char *)r->x[0], (const char *)r->x[0], (char *const *)r->x[1], (char *const *)r->x[2], 0);
	}
	*handled = 0;
	return 0;
}
