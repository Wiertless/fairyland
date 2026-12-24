// Linux signals for guests: actions, masks, pending sets, delivery on Linux arm64 rt_sigframes, rt_sigreturn.
//
// Delivery paths (all build the same frame from a Linux sigcontext of the interrupted state):
//  A. host signal while the thread runs guest code (fault, or the KICK signal another thread sent): the host
//     handler builds the frame and rewrites its own ucontext so the kernel "returns" into the guest handler.
//  B. at syscall return (lxk_syscall): the interrupted state is "just returned from the svc stub's call", i.e.
//     pc = the stub's `ldp x16, x30` with sp lx_stub_push below the guest sp; lx_restore jumps into the handler.
//  C. rt_sigreturn with more signals pending: chain into the next handler instead of resuming.
//     A call that ended in EINTR and may restart (SA_RESTART, restart_pc) gets pc = the start of the svc stub and its
//     original x0 instead, as Linux backs pc up to the svc: resuming that state makes the syscall again.
// Pending signals are queued with their siginfo (below, "pending signals").
// Async signals reach a thread inside lxk only at syscall return (blocking host calls return EINTR on KICK).
// Job control: a stop parks every guest thread (park) where it would have delivered a signal. The host process is
// never stopped: lxk's own threads (kernel connection, server) must keep running.
#include "lxk.h"
#include <errno.h>
#include <mach/mach.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#define KICK SIGUSR2  // host signal that interrupts a guest thread so it picks up a pending guest signal
#define BIT(s) (1ull << ((s) - 1))
#define UNBLOCKABLE (BIT(9) | BIT(19))  // SIGKILL, SIGSTOP
#define STOPS (BIT(19) | BIT(20) | BIT(21) | BIT(22))  // SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU
#define L_SA_SIGINFO 0x4
#define L_SA_ONSTACK 0x08000000
#define L_SA_RESTORER 0x04000000
#define L_SA_RESTART 0x10000000
#define L_SA_NODEFER 0x40000000
#define L_SA_RESETHAND 0x80000000u
#define SIG_DFL_ 0
#define SIG_IGN_ 1

struct l_sigaction { uint64_t handler, flags, restorer, mask; };
static struct l_sigaction acts[65];
static pthread_mutex_t act_lock = PTHREAD_MUTEX_INITIALIZER;
_Static_assert(sizeof acts == LX_SIGACTS_SIZE, "fork image layout");
// Thread t's actions: a vfork child running on t has its own (lxk.h struct lx_vview), the process's otherwise.
static struct l_sigaction *acts_of(struct lx_thread *t) {
	return t && t->vfork ? (struct l_sigaction *)((struct lx_vview *)t->vfork)->acts : acts;
}
// SIGCHLD set to SIG_IGN or with SA_NOCLDWAIT: children are reaped at exit, wait4 gives ECHILD once none is left.
int lx_signal_nocldwait(void) {
	pthread_mutex_lock(&act_lock);
	struct l_sigaction a = acts[17];
	pthread_mutex_unlock(&act_lock);
	return a.handler == SIG_IGN_ || (a.flags & 2);
}
int lx_signal_nocldstop(void) {
	pthread_mutex_lock(&act_lock);
	int r = (acts[17].flags & 1) != 0;  // SA_NOCLDSTOP
	pthread_mutex_unlock(&act_lock);
	return r;
}
// Blocked or ignored by the calling thread (the tty's SIGTTIN / SIGTTOU rules)
int lx_signal_shielded(int sig) {
	struct lx_thread *t = lx_self();
	pthread_mutex_lock(&act_lock);
	int r = (t->blocked & BIT(sig)) || acts_of(t)[sig].handler == SIG_IGN_;
	pthread_mutex_unlock(&act_lock);
	return r;
}
void lx_signal_save(void *out) { pthread_mutex_lock(&act_lock); memcpy(out, acts_of(lx_self()), sizeof acts); pthread_mutex_unlock(&act_lock); }
// A fork child here starts ~100-200 ms after fork returned in the parent (Linux: microseconds), and with the
// parent's dispositions. A signal the parent sends right after fork (`sleep 30 & kill $!` in interactive ash, which
// ignores SIGTERM until its child resets it) would always find the inherited SIG_IGN and be dropped. So for a short
// window after a fork resumes, a signal from another process that finds SIG_IGN is held, raised if the child
// changes that disposition, and dropped at execve or when the window ends.
// shortcut: deviates from Linux (an ignored signal is discarded at send); remove once children start from a
// pre-started pool fast enough to win this race themselves.
static uint64_t held;
static struct timespec fork_resumed;
static int in_fork_window(void) {
	if (!fork_resumed.tv_sec) return 0;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (now.tv_sec - fork_resumed.tv_sec < 1) return 1;
	fork_resumed.tv_sec = 0;
	return 0;
}
// ---- pending signals ----
// As Linux keeps them: a set per thread (t->pending, tkill and friends) and one for the process (shared, kill and
// friends; whichever thread does not block it takes it), and the siginfo of each in a queue. A standard signal is
// pending once, with the siginfo of the first; a real-time one as often as it was sent.
#define SI_TIMER_ (-2)
static _Atomic uint64_t shared;
struct sq { struct sq *next; struct lx_thread *t; int sig; struct lk_sinfo si; };  // t NULL: the process's
static struct sq *queue;  // oldest first
static int queued;
// Taken by senders and takers. The KICK handler takes it only when it interrupted guest code, which holds no lock.
static pthread_mutex_t ql = PTHREAD_MUTEX_INITIALIZER;

// (a vfork child has none of its parent's: what comes for the process it runs on waits for the parent's return)
static uint64_t pending_of(struct lx_thread *t) { return atomic_load(&t->pending) | (t->vfork ? 0 : atomic_load(&shared)); }
uint64_t lx_signal_pending(void) { return pending_of(lx_self()); }

// 0, or -EAGAIN: a real-time signal past RLIMIT_SIGPENDING (a kill() then only leaves it pending). Holds ql.
static long enqueue(struct lx_thread *t, int sig, const struct lk_sinfo *si) {
	if (t && t->gone) return 0;  // it was found just before it left: as if the signal had come first
	_Atomic uint64_t *set = t ? &t->pending : &shared;
	int have = (atomic_load(set) & BIT(sig)) != 0, room = (uint64_t)queued < lx_rlim_cur(11);
	struct sq **pp = &queue;
	for (; *pp; pp = &(*pp)->next) {
		struct sq *e = *pp;
		// an expiration of a timer whose signal still waits counts as an overrun
		if (si->code == SI_TIMER_ && e->t == t && e->sig == sig && e->si.code == SI_TIMER_ && (uint32_t)e->si.a == (uint32_t)si->a) {
			uint64_t n = (e->si.a >> 32) + (si->a >> 32) + 1;
			e->si.a = (uint32_t)e->si.a | (n > 0x7fffffff ? 0x7fffffff : n) << 32;
			return 0;
		}
	}
	if (sig < 32 && have) return 0;
	int keep = room || si->code == SI_TIMER_ || (sig < 32 && si->code >= 0);
	if (!keep && sig >= 32 && si->code != 0) return -11;
	if (keep) {
		struct sq *e = malloc(sizeof *e);
		if (!e) return -11;
		*e = (struct sq){NULL, t, sig, *si};
		*pp = e;
		queued++;
	}
	atomic_fetch_or(set, BIT(sig));
	return 0;
}

// Takes the lowest signal of `want` pending for t (its own before the process's), with its siginfo. 0: none
static int take(struct lx_thread *t, uint64_t want, struct lk_sinfo *si) {
	if (!(pending_of(t) & want)) return 0;
	pthread_mutex_lock(&ql);
	uint64_t p = pending_of(t) & want;
	int sig = p & BIT(31) ? 31 : p ? __builtin_ctzll(p) + 1 : 0;  // SIGSYS first: its handler answers for the syscall in its frame
	if (sig) {
		struct lx_thread *of = atomic_load(&t->pending) & BIT(sig) ? t : NULL;
		int found = 0, more = 0;
		*si = (struct lk_sinfo){0};  // SI_USER from nobody: sent when the queue was full
		for (struct sq **pp = &queue; *pp;) {
			struct sq *e = *pp;
			if (e->t != of || e->sig != sig) { pp = &e->next; continue; }
			if (found) { more = 1; break; }
			found = 1;
			*si = e->si;
			*pp = e->next;
			free(e);
			queued--;
		}
		if (!more) atomic_fetch_and(of ? &of->pending : &shared, ~BIT(sig));
	}
	pthread_mutex_unlock(&ql);
	if (sig && si->code == SI_TIMER_) lx_timer_taken((int)(uint32_t)si->a, (int)(si->a >> 32));
	return sig;
}
int lx_signal_take(uint64_t want, struct lk_sinfo *si) { return take(lx_self(), want, si); }  // signalfd

// Drops queue entries: of thread t (NULL: the process's), or of everyone (all), for the signals in sigs. Holds ql.
static void drop(struct lx_thread *t, int all, uint64_t sigs) {
	for (struct sq **pp = &queue; *pp;) {
		struct sq *e = *pp;
		if ((all || e->t == t) && sigs & BIT(e->sig)) { *pp = e->next; free(e); queued--; }
		else pp = &e->next;
	}
}
void lx_signal_discard(uint64_t sigs) {  // in every thread and the process (ignored, stop / SIGCONT)
	pthread_mutex_lock(&ql);
	drop(NULL, 1, sigs);
	atomic_fetch_and(&shared, ~sigs);
	lx_threads_discard(sigs);
	pthread_mutex_unlock(&ql);
}
static void flush(void) {
	pthread_mutex_lock(&ql);
	drop(NULL, 1, ~0ull);
	atomic_store(&shared, 0);
	pthread_mutex_unlock(&ql);
}

// A process signal t was to take and will not (it blocks it now, or goes away): another thread's turn
void lx_signal_retarget(struct lx_thread *t, uint64_t sigs) {
	for (uint64_t p = atomic_load(&shared) & sigs; p; p &= p - 1) {
		struct lx_thread *u = lx_find_first_unblocked(p & -p);
		if (u && u != t) lx_kick_thread(u);
	}
}
void lx_signal_thread_drop(struct lx_thread *t, int gone) {  // what was sent to t alone; gone: and all that will be
	pthread_mutex_lock(&ql);
	drop(t, 0, ~0ull);
	atomic_store(&t->pending, 0);
	t->gone = (uint8_t)gone;
	pthread_mutex_unlock(&ql);
}
void lx_signal_thread_gone(struct lx_thread *t) {  // past unregistering
	lx_signal_thread_drop(t, 1);
	lx_signal_retarget(t, ~t->blocked);
}
void lx_signal_move(struct lx_thread *from, struct lx_thread *to) {  // execve from another thread keeps its signals
	pthread_mutex_lock(&ql);
	for (struct sq *e = queue; e; e = e->next) if (e->t == from) e->t = to;
	atomic_fetch_or(&to->pending, atomic_exchange(&from->pending, 0));
	pthread_mutex_unlock(&ql);
}

// ---- stop and continue ----
static _Atomic uint32_t stop_sig;  // the stop in effect, 0: none; every guest thread parks. A ticket (count << 8 | signal), so
                                   // that a thread whose stop the server refuses ends that one, not a newer one
static _Atomic uint32_t post_gen;  // cont_gen when the latest stop signal was sent to us
static _Atomic uint32_t cont_gen;  // the server's SIGCONT count, as of the last one that reached us
static __thread unsigned stops;    // stops this thread went through (its interrupted syscall restarts)
void lx_signal_traced_stop(struct lx_thread *t, int on) {  // ptrace.c: a stop is as good as parked
	stops += on;
	atomic_store(&t->parked, on);
}
void lx_signal_cont_gen(uint32_t gen) { atomic_store(&cont_gen, gen); }

// Parked threads sleep on this word; it changes whenever something park() waits for may have. An address wait, not a
// condition variable: park() also runs in the KICK handler.
static _Atomic uint32_t park_word;
void lx_park_wake(void) {  // after the change
	atomic_fetch_add(&park_word, 1);
	if (__builtin_available(macOS 14.4, iOS 17.4, *))
		os_sync_wake_by_address_all((void *)&park_word, 4, OS_SYNC_WAKE_BY_ADDRESS_NONE);
}

// Waits out a stop (only: that one, or any if 0). SIGKILL and the guest ending get the thread out.
static void park(struct lx_thread *t, uint32_t only) {
	stops++;
	int e = errno;
	atomic_store(&t->parked, 1);
	for (;;) {
		uint32_t w = atomic_load(&park_word);  // before the checks: a change after them ends the wait at once
		uint32_t s = atomic_load(&stop_sig);
		if (!s || (only && s != only) || atomic_load(&lx_exiting) || pending_of(t) & BIT(9)) break;
		if (__builtin_available(macOS 14.4, iOS 17.4, *)) {
			if (os_sync_wait_on_address((void *)&park_word, w, 4, OS_SYNC_WAIT_ON_ADDRESS_NONE) >= 0 || errno == EINTR) continue;
		}
		// shortcut: polls where the host has no address wait (before iOS 17.4 / macOS 14.4)
		struct timespec ts = {0, 10000000};
		nanosleep(&ts, NULL);
	}
	atomic_store(&t->parked, 0);
	errno = e;
}

// The default action of a stop signal. The server has the last word: not in an orphaned process group (except
// SIGSTOP), and not if a SIGCONT was sent after it.
static void stop(struct lx_thread *t, int sig) {
	static _Atomic uint32_t count;
	uint32_t gen = atomic_load(&post_gen);
	for (;;) {
		uint32_t now = 0, mine = atomic_fetch_add(&count, 1) << 8 | (uint32_t)sig;
		if (atomic_compare_exchange_strong(&stop_sig, &now, mine)) {
			if (!lk_stopped(sig, gen)) {
				lx_threads_kick();  // the others park too
				park(t, 0);
				return;
			}
			atomic_compare_exchange_strong(&stop_sig, &mine, 0);
			lx_park_wake();  // threads that joined this stop
			stops++;
			return;
		}
		// Another thread's stop: wait it out, then ask for ours, as that one may have been older and refused. If it was
		// ended by a SIGCONT, ours is older than that and refused itself.
		park(t, now);
		if (atomic_load(&lx_exiting) || pending_of(t) & BIT(9)) return;
	}
}

void lx_signal_recycle(void) { held = 0; fork_resumed.tv_sec = 0; stop_sig = 0; cont_gen = post_gen = 0; flush(); }
void lx_signal_fork_resumed(void) { clock_gettime(CLOCK_MONOTONIC, &fork_resumed); }

static struct lk_sinfo held_si[65];
void lx_signal_remote(int sig, const struct lk_sinfo *si) {  // a signal from another process (kernel server)
	pthread_mutex_lock(&act_lock);
	int hold = sig >= 1 && sig <= 64 && sig != 18 && acts[sig].handler == SIG_IGN_ && in_fork_window();
	if (hold) held |= BIT(sig), held_si[sig] = *si;
	pthread_mutex_unlock(&act_lock);
	if (!hold && lx_signal_send(NULL, sig, si)) LOG("[lxk] signal %d dropped: the queue is full", sig);
}

void lx_signal_clear_handlers(void *p) {
	struct l_sigaction *a = p;
	for (int i = 0; i < 65; i++)
		if (a[i].handler != SIG_IGN_) a[i] = (struct l_sigaction){0};
}

void lx_signal_exec(void) {
	pthread_mutex_lock(&act_lock);
	struct lx_thread *t = lx_self();
	if (!t || !t->vfork) { held = 0; fork_resumed.tv_sec = 0; }  // a vfork child's exec leaves the parent's
	lx_signal_clear_handlers(acts_of(t));  // SIG_IGN stays, handlers go
	pthread_mutex_unlock(&act_lock);
}
void lx_signal_load(const void *in) { pthread_mutex_lock(&act_lock); memcpy(acts_of(lx_self()), in, sizeof acts); pthread_mutex_unlock(&act_lock); }

struct l_fpsimd { uint32_t magic, size, fpsr, fpcr; uint8_t v[512]; };
struct l_sigcontext {
	uint64_t fault_address, regs[31], sp, pc, pstate;
	union { uint8_t reserved[4096]; struct l_fpsimd fp; } __attribute__((aligned(16)));
};
struct l_ucontext {
	uint64_t uc_flags, uc_link;
	struct { uint64_t sp; int32_t flags, pad; uint64_t size; } uc_stack;
	uint64_t uc_sigmask;
	uint8_t unused[120];
	struct l_sigcontext uc_mcontext __attribute__((aligned(16)));
};
struct l_siginfo { int32_t signo, errno_, code, pad; uint64_t a, b; uint8_t rest[96]; };
struct l_rt_sigframe { struct l_siginfo info; struct l_ucontext uc; uint64_t fp, lr; };
_Static_assert(offsetof(struct l_sigcontext, reserved) == 288, "sigcontext");
_Static_assert(offsetof(struct l_ucontext, uc_mcontext) == 176, "ucontext");
_Static_assert(sizeof(struct l_siginfo) == 128, "siginfo");
_Static_assert(offsetof(struct l_sigcontext, fp) + offsetof(struct l_fpsimd, v) == 304, "lx_restore offsets");

static void fill_fpsimd(struct l_sigcontext *sc, const void *v, uint32_t fpsr, uint32_t fpcr) {
	memset(sc->reserved, 0, sizeof sc->reserved);
	sc->fp.magic = 0x46508001;
	sc->fp.size = sizeof sc->fp;
	sc->fp.fpsr = fpsr;
	sc->fp.fpcr = fpcr;
	memcpy(sc->fp.v, v, 512);  // the zeroed header after it terminates the record list
}

// Also true once the guest is ending: every wait that polls this (wait4, sigsuspend...) ends with EINTR and the
// thread leaves at lxk_syscall's lx_check_exiting.
static uint64_t takeable(struct lx_thread *t) {
	// a vfork child leaves stops for the parent whose process it runs on (its own wait in the server until exec)
	return pending_of(t) & ~t->blocked & ~(t->vfork ? STOPS : 0);
}
int lx_signal_deliverable(struct lx_thread *t) {
	return t && (takeable(t) != 0 || atomic_load(&lx_exiting) || lx_pt_wants(t));
}

// The mask is swapped in before the wait and back after it, unless the wait ends in EINTR with a signal to
// deliver: then the handler frame records the old mask (saved_mask, as rt_sigsuspend) and sigreturn restores it.
// A signal sent after the pending check but before the host call blocks: see rekick.
long lx_sigmask_begin(const uint64_t *mask, uint64_t size) {
	if (!mask) return 0;
	if (size != 8) return -22;
	struct lx_thread *t = lx_self();
	uint64_t m = *mask & ~UNBLOCKABLE;
	t->saved_mask = t->blocked;
	t->saved_mask_valid = 1;
	t->blocked = m;
	return lx_signal_deliverable(t) ? -4 : 0;
}

long lx_sigmask_end(const uint64_t *mask, long rc) {
	if (!mask) return rc;
	struct lx_thread *t = lx_self();
	if (rc == -4 && lx_signal_deliverable(t)) return rc;  // lx_on_syscall_return runs the handler
	t->blocked = t->saved_mask;
	t->saved_mask_valid = 0;
	return rc;
}

static void fill_info(struct l_siginfo *i, int sig, const struct lk_sinfo *si) {
	memset(i, 0, sizeof *i);
	i->signo = sig;
	i->errno_ = si->err;
	i->code = si->code;
	i->a = si->a;
	i->b = si->b;
}

// sc: the state the thread is in, which a tracer may look at
static int take_signal(struct lx_thread *t, struct lk_sinfo *si, struct l_sigcontext *sc) {
	if (t->pt) lx_pt_interrupted(t, sc->regs, sc->fp.v);
	for (;;) {
		int sig = take(t, ~t->blocked & ~(t->vfork ? STOPS : 0), si);
		if (!sig || !t->pt) return sig;
		sig = lx_pt_signal(t, sig, si, sc->regs, sc->fp.v);  // the tracer's signal-delivery stop
		if (sig && !(t->blocked & BIT(sig))) return sig;
		if (sig) lx_signal_send(t, sig, si);  // blocked: pending again
	}
}

// SIGCHLD, SIGCONT, SIGURG, SIGWINCH; the others stop (STOPS) or terminate by default
static int default_ignores(int sig) { return sig == 17 || sig == 18 || sig == 23 || sig == 28; }

int lx_signal_fatal(void) {
	struct lx_thread *t = lx_self();
	uint64_t p = takeable(t) & ~STOPS;
	if (!p) return 0;
	pthread_mutex_lock(&act_lock);
	int r = 0;
	for (; p && !r; p &= p - 1) {
		int sig = __builtin_ctzll(p) + 1;
		r = acts_of(t)[sig].handler == SIG_DFL_ && !default_ignores(sig);
	}
	pthread_mutex_unlock(&act_lock);
	return r;
}

// Builds the frame for `sig` over the interrupted state `in`; fills `out` with the handler's entry state.
// Returns 1 if a handler is to run, 0 if the signal was ignored. Default-terminating signals end the guest.
static int setup_frame(struct lx_thread *t, int sig, const struct l_sigcontext *in, const struct lk_sinfo *si,
                       struct l_sigcontext *out) {
	pthread_mutex_lock(&act_lock);
	struct l_sigaction a = acts_of(t)[sig];
	if (a.handler > SIG_IGN_ && (a.flags & L_SA_RESETHAND)) acts_of(t)[sig].handler = SIG_DFL_;
	pthread_mutex_unlock(&act_lock);
	if (a.handler == SIG_IGN_ || (a.handler == SIG_DFL_ && default_ignores(sig))) return 0;
	if (a.handler == SIG_DFL_ && (STOPS & BIT(sig))) {
		if (t->pt) lx_pt_group_stop(t, sig, (void *)in->regs, in->fp.v);
		else stop(t, sig);
		return 0;
	}
	if (a.handler == SIG_DFL_) {
		LOG("[lxk] tid %d: fatal signal %d (pc %#llx)", t->tid, sig, (unsigned long long)in->pc);
		lx_exit_group(-1000 - sig);
	}
	uint64_t restorer = a.flags & L_SA_RESTORER ? a.restorer : lx_vdso_sigreturn();  // Linux arm64: the vDSO's
	if (!restorer) { LOG("[lxk] signal %d handler without SA_RESTORER and no vDSO", sig); lx_exit_group(-1000 - sig); }
	uint64_t sp = in->sp;
	int on_alt = t->ss_size && sp > t->ss_sp && sp <= t->ss_sp + t->ss_size;
	if ((a.flags & L_SA_ONSTACK) && t->ss_size && !on_alt && !(t->ss_flags & 2)) sp = t->ss_sp + t->ss_size;
	struct l_rt_sigframe *f = (struct l_rt_sigframe *)((sp - sizeof *f) & ~15ull);
	// a stack that is full, or none. shortcut: Linux would give a SIGSEGV handler on another stack a chance
	if (lx_copy(f, "", 1) || lx_copy((char *)(f + 1) - 1, "", 1)) {
		LOG("[lxk] tid %d: no stack at %p for the handler of signal %d", t->tid, (void *)f, sig);
		lx_exit_group(-1000 - 11);
	}
	fill_info(&f->info, sig, si);
	f->uc.uc_flags = 0;
	f->uc.uc_link = 0;
	f->uc.uc_stack.sp = t->ss_sp;
	f->uc.uc_stack.size = t->ss_size;
	f->uc.uc_stack.flags = t->ss_size ? (on_alt ? 1 : 0) : 2;
	f->uc.uc_sigmask = t->saved_mask_valid ? t->saved_mask : t->blocked;
	t->saved_mask_valid = 0;
	memcpy(&f->uc.uc_mcontext, in, sizeof *in);
	f->uc.uc_mcontext.regs[18] = t->x18;
	f->fp = in->regs[29];
	f->lr = in->pc;
	t->blocked |= a.mask | (a.flags & L_SA_NODEFER ? 0 : BIT(sig));
	t->blocked &= ~UNBLOCKABLE;
	memcpy(out, in, sizeof *in);
	out->regs[0] = (uint64_t)sig;
	out->regs[1] = (uint64_t)&f->info;
	out->regs[2] = (uint64_t)&f->uc;
	out->regs[29] = (uint64_t)&f->fp;
	out->regs[30] = restorer;
	out->sp = (uint64_t)f;
	out->pc = a.handler;
	return 1;
}

// Jumps into guest context sc (all registers, nzcv, fpsimd) through Darwin's own signal return: KICK to this
// thread, whose handler copies sc into the host ucontext. Loading the registers by hand needs a base register
// that survives the loads, and only x18 is free then, which XNU may change at any context switch (to 0, which
// restore_fixup repaired, but also to other values: registers from elsewhere, phosh's GTK loops ran off their
// buffers; test/guest/sigweb.c).
static __thread const struct l_sigcontext *resume_req;
static __attribute__((noreturn)) void resume(struct lx_thread *t, const struct l_sigcontext *sc) {
	t->pad[1] = 0;
	resume_req = sc;
	sigset_t k;
	sigemptyset(&k);
	sigaddset(&k, KICK);
	pthread_sigmask(SIG_UNBLOCK, &k, NULL);
	pthread_kill(pthread_self(), KICK);
	LOG("[lxk] signal return: KICK to self did not arrive");
	abort();
}

static void to_darwin_full(ucontext_t *uc, const struct l_sigcontext *sc) {
	struct __darwin_arm_thread_state64 *ss = &uc->uc_mcontext->__ss;
	struct __darwin_arm_neon_state64 *ns = &uc->uc_mcontext->__ns;
	for (int i = 0; i < 29; i++) ss->__x[i] = sc->regs[i];
	ss->__fp = sc->regs[29];
	ss->__lr = sc->regs[30];
	ss->__sp = sc->sp;
	ss->__pc = sc->pc;
	ss->__cpsr = (ss->__cpsr & ~0xf0000000u) | ((uint32_t)sc->pstate & 0xf0000000u);
	memcpy(ns->__v, sc->fp.v, sizeof ns->__v);
	ns->__fpsr = sc->fp.fpsr;
	ns->__fpcr = sc->fp.fpcr;
}

static int sock_timeout(uint64_t gfd, int opt) {
	struct timeval tv = {0};
	socklen_t n = sizeof tv;
	int h = lx_fd_host((int)gfd), kind = lx_fd_tty((int)gfd);
	if (kind && kind < LX_DEV_DRM) return 0;  // (a terminal's is no timeout, lx_tty_kind)
	return h >= 0 && !getsockopt(h, SOL_SOCKET, opt, &tv, &n) && (tv.tv_sec || tv.tv_usec);
}

// Where to resume to make the syscall in t->sc again after EINTR, or 0 if Linux fails it with EINTR.
// why HANDLER: one with SA_RESTART ran (signal(7): not sleeps, poll/select/epoll, sigsuspend, sockets with a timeout,
// futex waits with a timeout). STOPPED: a stop with no handler, after which sleeps, poll, select, sigsuspend and futex
// waits go on too (epoll and timed sockets still fail). NOTHING: only a KICK, for a signal that is blocked or that the
// thread has taken already; Linux would not have woken the call, so all go on (shortcut: a timed socket's timeout
// starts again). ppoll and pselect6 wait for what they wrote back as left (misc.c), sleeps, epoll and futex waits
// until their old deadline (t->deadline).
enum { HANDLER, STOPPED, NOTHING };
// Linux makes these again whatever the handler's flags (ERESTARTNOINTR): futex LOCK_PI, WAIT_REQUEUE_PI, LOCK_PI2
static int nointr(const struct lx_thread *t) {
	int op = (int)t->sc[2] & 127;
	return t->sc[0] == 98 && (op == 6 || op == 11 || op == 13);
}
static uint64_t restart_pc(struct lx_thread *t, const struct lx_regs *r, int why) {
	const uint64_t *a = &t->sc[1];
	switch (t->sc[0]) {
	case 29: case 32: case 56: case 67: case 68: case 69: case 70: case 95: case 260: break;  // tty ioctl, flock, openat (fifo), p*v, wait
	case 72: case 73: case 101: case 115: case 133: if (why == HANDLER) return 0; break;  // pselect, ppoll, sleeps, sigsuspend
	case 188: case 189: if (why == HANDLER) return 0; break;  // msgrcv, msgsnd
	case 22: case 441: if (why != NOTHING) return 0; break;  // epoll_pwait, epoll_pwait2
	case 25: if (a[1] != 7 && a[1] != 38) return 0; break;                          // fcntl: F_SETLKW, F_OFD_SETLKW
	case 203: if (why != NOTHING && sock_timeout(a[0], SO_SNDTIMEO)) return 0; break;  // connect (net.c waits on)
	case 71: if (!a[2]) return 0; break;  // sendfile: without an offset, input already read may be gone
	case 98: if (!nointr(t) && (((a[1] & 127) != 0 && (a[1] & 127) != 9) || (a[3] && why == HANDLER))) return 0; break;  // futex WAIT, WAIT_BITSET
	case 63: case 65: case 202: case 242: case 207: case 212: case 243:  // read, readv, accept, accept4, recvfrom, recv(m)msg
		if (why != NOTHING && sock_timeout(a[0], SO_RCVTIMEO)) return 0;
		break;
	case 64: case 66: case 206: case 211: case 269:  // write, writev, sendto, send(m)msg
		if (why != NOTHING && sock_timeout(a[0], SO_SNDTIMEO)) return 0;
		break;
	default: return 0;
	}
	// Every lxconv format's iOS svc stub is stp x16, x30, [sp, #-push]!; mrs; ldr; ldr; blr x30; then r->pad (lx_abi.h)
	const uint32_t *w = (const uint32_t *)r->pad;
	uint32_t stp = 0xA9807BF0u | ((uint32_t)-(int32_t)(lx_stub_push(r) / 8) & 0x7f) << 15;
	return w[-1] == 0xD63F03C0u && w[-5] == stp ? r->pad - 20 : 0;
}

// The guest state after syscall r returned v, or, with `again` (restart_pc), before it is made again.
static void syscall_state(struct lx_thread *t, const struct lx_regs *r, long v, uint64_t again, struct l_sigcontext *in) {
	memcpy(in->regs, r->x, sizeof in->regs);
	if (again) {
		memcpy(in->regs, &t->sc[1], 6 * sizeof *in->regs);
		in->sp = r->sp;
		in->pc = again;
	} else {
		in->regs[0] = (uint64_t)v;
		in->sp = r->sp - lx_stub_push(r);  // stub still has the guest's x16/x30 pushed
		in->pc = r->pad;                   // the stub's `ldp x16, x30, [sp], #push`
	}
}

// Path B (and syscall-time synchronous signals): called at the end of every lxk_syscall.
void lx_on_syscall_return(struct lx_thread *t, struct lx_regs *r, long v) {
	t->in_sys = 0;
	t->restarted = 0;
	uint64_t again = v == -4 ? restart_pc(t, r, HANDLER) : 0;
	if (!again && !lx_signal_deliverable(t) && !atomic_load(&stop_sig) && (v != -4 || !restart_pc(t, r, NOTHING))) return;
	t->in_sys = 2;
	unsigned before = stops;
	if (atomic_load(&stop_sig)) park(t, 0);
	static __thread struct l_sigcontext in, out;
	in.fault_address = 0;
	uint64_t fpsr, fpcr;
	__asm__ volatile("mrs %0, fpsr\n mrs %1, fpcr" : "=r"(fpsr), "=r"(fpcr));
	in.pstate = r->nzcv;
	fill_fpsimd(&in, LX_REGS_V(r), (uint32_t)fpsr, (uint32_t)fpcr);
	int sig, ran = 0;
	struct lk_sinfo si;
	if (t->pt) syscall_state(t, r, v, 0, &in);
	while ((sig = take_signal(t, &si, ran ? &out : &in))) {
		if (!ran) {  // the first handler's SA_RESTART decides, as on Linux
			pthread_mutex_lock(&act_lock);
			uint64_t fl = acts_of(t)[sig].flags;
			pthread_mutex_unlock(&act_lock);
			syscall_state(t, r, v, fl & L_SA_RESTART || nointr(t) ? again : 0, &in);
		}
		if (setup_frame(t, sig, ran ? &out : &in, &si, &out)) ran = 1;
	}
	if (stops != before && atomic_load(&lx_exiting)) lx_check_exiting(t);  // the guest ended while we were stopped
	t->in_sys = 0;
	if (ran) resume(t, &out);
	// rt_sigsuspend woken by a signal that needed no frame (ignored meanwhile, a stop): the old mask comes back now,
	// before the call may be made again
	if (t->saved_mask_valid) { t->blocked = t->saved_mask; t->saved_mask_valid = 0; }
	if (v == -4) again = restart_pc(t, r, stops != before ? STOPPED : NOTHING);
	if (again) {  // no handler ran (a stop, ignored meanwhile, or a late KICK for one already handled): no EINTR on Linux
		syscall_state(t, r, v, again, &in);
		t->restarted = (int)t->sc[0];
		resume(t, &in);
	}
}

static long sys_rt_sigreturn(struct lx_thread *t, struct lx_regs *r) {
	struct l_rt_sigframe *f = (struct l_rt_sigframe *)r->sp;
	t->in_sys = 2;
	t->blocked = f->uc.uc_sigmask & ~UNBLOCKABLE;
	t->x18 = f->uc.uc_mcontext.regs[18];
	if (t->pt) lx_pt_leave(t, r, (long)f->uc.uc_mcontext.regs[0]);  // (a tracer counts entries and exits)
	static __thread struct l_sigcontext out;
	const struct l_sigcontext *cur = &f->uc.uc_mcontext;
	int sig;
	struct lk_sinfo si;
	static __thread struct l_sigcontext seen;
	if (t->pt) memcpy(&seen, cur, sizeof seen);
	while ((sig = take_signal(t, &si, cur == &out ? &out : &seen)))
		if (setup_frame(t, sig, cur, &si, &out)) cur = &out;
	t->in_sys = 0;
	resume(t, cur);
}

static struct lk_sinfo from_self(int code) {
	return (struct lk_sinfo){.code = code, .a = (uint32_t)lx_getpid() | (uint64_t)lx_cred.u[0] << 32};
}

// Sends sig to thread t, or to the process (t NULL). -> 0, -EAGAIN (the queue is full, real-time signals only)
long lx_signal_send(struct lx_thread *t, int sig, const struct lk_sinfo *si) {
	if (!lx_main_thread->host || !lxk_cfg) return 0;  // no guest running
	// generating SIGCONT discards pending stops and the reverse; SIGCONT resumes even if blocked or ignored
	if (sig == 18) lx_signal_discard(STOPS);
	else if (STOPS & BIT(sig)) {
		lx_signal_discard(BIT(18));
		atomic_store(&post_gen, atomic_load(&cont_gen));
	}
	struct lx_thread *to = t, *self = lx_self();
	if (!to) to = self && !self->vfork && !(self->blocked & BIT(sig)) ? self : lx_find_first_unblocked(BIT(sig));
	if (!to) to = lx_main_thread;
	// As Linux: an unblocked signal whose action is to ignore it is discarded when sent, so it never interrupts a
	// blocking call (SIGCHLD with SIG_DFL must not make wait4 fail with EINTR). One for the process goes by the
	// process's actions, and by the parent's mask where only a vfork child's thread is left (posix_spawn resets the
	// child's: the parent lost a SIGCHLD that came then)
	uint64_t h = (t ? acts_of(to) : acts)[sig].handler;
	int away = !t && to->vfork;
	uint64_t blocked = away ? lx_vfork_mask(to) : to->blocked;
	long e = 0;
	if ((blocked & BIT(sig)) || to->pt || (h != SIG_IGN_ && !(h == SIG_DFL_ && default_ignores(sig)))) {
		pthread_mutex_lock(&ql);
		e = enqueue(t, sig, si);
		pthread_mutex_unlock(&ql);
		if (!e) {
			lx_signalfd_wake(sig);
			// One that blocks it has nothing to hear, and its calls go on undisturbed. If it unblocks it just now (ppoll's
			// mask, sigprocmask) it looks at `pending` after writing `blocked`, and here it is the other way round: one
			// of the two sees the other's
			if (to != self && !away && (!(blocked & BIT(sig)) || to->pt)) lx_thread_poke(to);
			if (!t || to != self) lx_futex_kick();
		}
	}
	if (sig == 18) {
		atomic_store(&stop_sig, 0);  // after queueing: a parked thread wakes to find SIGCONT pending
		lx_park_wake();
	}
	return e;
}

void lx_signal_force(struct lx_thread *t, int sig, const struct lk_sinfo *si) {
	pthread_mutex_lock(&act_lock);
	uint64_t h = acts_of(t)[sig].handler;
	pthread_mutex_unlock(&act_lock);
	if (h == SIG_DFL_ || h == SIG_IGN_ || t->blocked & BIT(sig)) lx_exit_group(-1000 - sig);
	lx_signal_send(t, sig, si);
}

void lx_signal_thread(struct lx_thread *t, int sig) {  // lxk's own for a thread (SIGPIPE, SIGXFSZ)
	struct lk_sinfo si = from_self(0 /* SI_USER */);
	lx_signal_send(t, sig, &si);
}

// From the "kernel" to the process (tty ^C, SIGWINCH, SIGALRM).
void lx_signal_process(int sig) {
	struct lk_sinfo si = {.code = 0x80 /* SI_KERNEL */};
	lx_signal_send(NULL, sig, &si);
}

// Interrupts a blocking host call in thread t (EINTR) without a guest signal.
void lx_kick_thread(struct lx_thread *t) {
	if (t && t != lx_self()) lx_thread_poke(t);
}

// ---- host signal handlers (path A) ----
// ---- signals that find their thread inside lxk ----
// The EINTR a KICK causes comes to nothing if it lands between lxk's last look at `pending` and the blocking host
// call, or in some other host call on the way there; and one that meets resume()'s own KICK is swallowed. So a KICK
// that cannot act has this thread look again shortly, until its thread has taken the signal, or parked for the stop.
static semaphore_t again;
static void *rekick(void *arg) {
	for (;;) {
		if (semaphore_wait(again) != KERN_SUCCESS) continue;
		useconds_t us = 100;
		for (int round = 0; usleep(us), lx_threads_rekick(round < 10); round++)  // a thread may sit out a stop in a host call
			if (us < 100000) us *= 2;
	}
	return NULL;
}
int lx_signal_untaken(struct lx_thread *t, int stops) {
	return !atomic_load(&t->parked) && (takeable(t) || lx_pt_wants(t) || (stops && atomic_load(&stop_sig)));
}

static int in_guest_code(struct lx_thread *t, uint64_t pc) {
	return t && !t->in_sys && !(pc >= (uint64_t)lx_asm_begin && pc < (uint64_t)lx_asm_end);
}

static void from_darwin(const ucontext_t *uc, struct lx_thread *t, struct l_sigcontext *sc) {
	const struct __darwin_arm_thread_state64 *ss = &uc->uc_mcontext->__ss;
	const struct __darwin_arm_neon_state64 *ns = &uc->uc_mcontext->__ns;
	for (int i = 0; i < 29; i++) sc->regs[i] = ss->__x[i];
	sc->regs[18] = t->x18;
	sc->regs[29] = ss->__fp;
	sc->regs[30] = ss->__lr;
	sc->sp = ss->__sp;
	sc->pc = ss->__pc;
	sc->pstate = ss->__cpsr & 0xf0000000u;
	fill_fpsimd(sc, ns->__v, ns->__fpsr, ns->__fpcr);
}

static void to_darwin(ucontext_t *uc, const struct l_sigcontext *sc) {
	struct __darwin_arm_thread_state64 *ss = &uc->uc_mcontext->__ss;
	for (int i = 0; i < 29; i++) if (i != 18) ss->__x[i] = sc->regs[i];
	ss->__fp = sc->regs[29];
	ss->__lr = sc->regs[30];
	ss->__sp = sc->sp;
	ss->__pc = sc->pc;
}

static int linux_sig(int host) {
	switch (host) {
	case SIGSEGV: return 11; case SIGBUS: return 7; case SIGILL: return 4; case SIGFPE: return 8; case SIGTRAP: return 5;
	default: return 0;
	}
}

// What Linux makes of a fault: Darwin says SIGBUS whenever something is mapped there, Linux only behind the end of a
// mapped file and for a misaligned access; a forbidden one is SIGSEGV, SEGV_ACCERR (write barriers, guard pages)
static int fault_sig(int hs, const ucontext_t *uc, uint64_t addr, int *code) {
	int sig = linux_sig(hs);
	*code = 1;  // SEGV_MAPERR, BUS_ADRALN, ILL_ILLOPC, TRAP_BRKPT
	uint32_t esr = uc->uc_mcontext->__es.__esr, ec = esr >> 26;
	if (hs != SIGBUS || (esr & 0x3f) == 0x21 || ec == 0x22 || ec == 0x26) return sig;  // alignment: access, pc, sp
	int prot = lx_vm_prot(addr), need = ec == 0x20 ? PROT_EXEC : esr & 0x40 ? PROT_WRITE : PROT_READ;
	if (prot >= 0) *code = 2;  // SEGV_ACCERR, BUS_ADRERR
	return prot >= 0 && prot & need ? sig : 11;
}

static struct sigaction old[6];
static const int hosts[6] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGUSR2};

// XNU zeroed x18 while lx_restore was using it (lxk.c): put the frame back and retry the load, or, if the zeroed
// value was the jump target, go to the frame's pc. Guest x18 lives in t->x18, so the real x18 is ours.
static int restore_fixup(struct lx_thread *t, ucontext_t *uc, uint64_t pc) {
	struct __darwin_arm_thread_state64 *ss = &uc->uc_mcontext->__ss;
	const struct l_sigcontext *f = (const struct l_sigcontext *)t->pad[1];
	if (pc >= (uint64_t)lx_restore_x18 && pc < (uint64_t)lx_restore_x18_end && ss->__x[18] == 0) {
		ss->__x[18] = t->pad[1];
		return 1;
	}
	// shortcut: a guest jump to 0 after a signal return and before its next syscall is taken for this case
	if (pc == 0 && f->pc) { ss->__pc = f->pc; ss->__x[18] = f->pc; return 1; }
	return 0;
}

// Guest code may leave sp unaligned while it addresses memory through other registers (pixman's NEON asm:
// sub sp, sp, #0xe8). Linux code never touches memory through such an sp, but lxconv's stubs push scratch
// registers there and Darwin enforces sp alignment (SIGBUS). Emulate that one sp-based ldr/str/ldp/stp (64-bit,
// offset, pre- or post-index) and step over it. Returns 1 if it did.
// shortcut: a signal per stub access on those paths (slow); lxconv could track sp mod 16 per site instead.
static int sp_align_fixup(ucontext_t *uc) {
	struct __darwin_arm_thread_state64 *ss = &uc->uc_mcontext->__ss;
	uint64_t sp = ss->__sp;
	if (!(sp & 15)) return 0;
	uint32_t w = *(const uint32_t *)ss->__pc;
	if (((w >> 5) & 31) != 31) return 0;  // base register must be sp
#define XR(n) ((n) == 31 ? 0 : (n) == 29 ? ss->__fp : (n) == 30 ? ss->__lr : ss->__x[n])
#define XW(n, v) do { uint64_t v_ = (v); if ((n) == 29) ss->__fp = v_; else if ((n) == 30) ss->__lr = v_; \
                      else if ((n) < 29) ss->__x[n] = v_; } while (0)
	int rt = w & 31, rt2 = (w >> 10) & 31, pair = 0, load, wb = 0, post = 0;
	int64_t imm;
	uint32_t op = w & 0xFFC00000u;
	if (op == 0xA8800000u || op == 0xA8C00000u || op == 0xA9000000u || op == 0xA9400000u || op == 0xA9800000u ||
	    op == 0xA9C00000u) {  // stp/ldp x: post, offset, pre
		pair = 1; load = (w >> 22) & 1;
		imm = (int64_t)((uint64_t)((w >> 15) & 0x7f) << 57) >> 54;  // imm7 * 8
		post = (op & 0x01800000u) == 0x00800000u; wb = post || (op & 0x01800000u) == 0x01800000u;
	} else if (op == 0xF9000000u || op == 0xF9400000u) {  // str/ldr x, [sp, #imm12*8]
		load = (w >> 22) & 1; imm = (int64_t)((w >> 10) & 0xfff) * 8;
	} else if ((w & 0xFFA00400u) == 0xF8000400u) {  // str/ldr x, [sp, #imm9]! / [sp], #imm9 (bit 11: pre)
		load = (w >> 22) & 1; imm = (int64_t)((uint64_t)((w >> 12) & 0x1ff) << 55) >> 55;
		wb = 1; post = !((w >> 11) & 1);
	} else {
		return 0;
	}
	uint64_t a = post ? sp : sp + (uint64_t)imm;
	if (load) {
		uint64_t v[2];
		memcpy(v, (const void *)a, pair ? 16 : 8);
		XW(rt, v[0]);
		if (pair) XW(rt2, v[1]);
	} else {
		uint64_t v[2] = {XR(rt), pair ? XR(rt2) : 0};
		memcpy((void *)a, v, pair ? 16 : 8);
	}
	if (wb) ss->__sp = sp + (uint64_t)imm;
	ss->__pc += 4;
	return 1;
#undef XR
#undef XW
}

// Returns from the host signal into lx_thread_leave on the lxk stack instead of guest code
static void leave_guest(struct lx_thread *t, ucontext_t *uc) {
	uc->uc_mcontext->__ss.__sp = t->pad[0];
	uc->uc_mcontext->__ss.__pc = (uint64_t)lx_thread_leave;
}

static void on_host_signal(int hs, siginfo_t *si, void *ucv) {
	ucontext_t *uc = ucv;
	struct lx_thread *t = pthread_getspecific(LX_IOS_TSD_SLOT);
	if (!t && hs != KICK) {  // not a guest thread: not ours. Put the host's action back and re-fault into it.
		for (int i = 0; i < 6; i++) if (hosts[i] == hs) sigaction(hs, &old[i], NULL);
		return;
	}
	uint64_t pc = uc->uc_mcontext->__ss.__pc;
	static __thread struct l_sigcontext in, out;
	if (hs == KICK && resume_req) {  // resume(): this thread's own KICK, from lxk code
		to_darwin_full(uc, resume_req);
		resume_req = NULL;
		if (t && lx_signal_untaken(t, 1)) semaphore_signal(again);
		return;
	}
	if (hs == KICK) {
		// pc must be guest memory too: lx_on_syscall_return clears in_sys while still in lxk's C code (a frame
		// built there ran the guest handler on the host stack: storm in test/guest/exitgroup.c)
		int guest_pc = (pc >= lx_arena_lo && pc < lx_arena_hi) || lx_jit_owns(pc, 4);
		int guest = guest_pc && in_guest_code(t, pc);
		if (guest && atomic_load(&stop_sig)) park(t, 0);
		if (atomic_load(&lx_exiting)) {  // the guest is ending or execs: the EINTR, or out of guest code
			if (guest && !t->vfork) leave_guest(t, uc);
			return;
		}
		if (!guest) {  // inside lxk: the syscall's return delivers
			if (t && lx_signal_untaken(t, 1)) semaphore_signal(again);
			return;
		}
		if (!lx_signal_deliverable(t)) return;
		from_darwin(uc, t, &in);
		int sig, ran = 0;
		struct lk_sinfo gi;
		while ((sig = take_signal(t, &gi, ran ? &out : &in))) {
			if (setup_frame(t, sig, ran ? &out : &in, &gi, &out)) ran = 1;
		}
		if (ran) t->restarted = 0;  // the handler's calls are new ones
		if (atomic_load(&lx_exiting) && !t->vfork) leave_guest(t, uc);  // ended while a stop parked us here
		else if (ran) to_darwin(uc, &out);
		return;
	}
	if (t && t->pad[1] && (hs == SIGSEGV || hs == SIGBUS) && restore_fixup(t, uc, pc)) return;
	if ((hs == SIGSEGV || hs == SIGBUS) && lx_jit_on && in_guest_code(t, pc) && lx_jit_fault(uc, (uint64_t)si->si_addr)) return;
	if (hs == SIGBUS && in_guest_code(t, pc) && sp_align_fixup(uc)) return;
	// iOS traps EL0 reads of CTR_EL0 (S11 step 6: SIGILL); Linux allows them (libgcc __clear_cache, JITs). Emulate:
	// 64-byte I/D lines and granules, PIPT, IDC=DIC=0. Lines smaller than the real ones are safe for maintenance loops.
	if (hs == SIGILL && t && in_guest_code(t, pc) && (*(const uint32_t *)pc & 0xffffffe0u) == 0xd53b0020u) {
		unsigned rt = *(const uint32_t *)pc & 31;
		struct __darwin_arm_thread_state64 *ss = &uc->uc_mcontext->__ss;
		// shortcut: an x18 destination isn't routed to the guest's x18 slot, add it if a guest ever does that
		if (rt < 29) ss->__x[rt] = 0x8444c004u;
		else if (rt == 29) ss->__fp = 0x8444c004u;
		else if (rt == 30) ss->__lr = 0x8444c004u;
		uc->uc_mcontext->__ss.__pc = pc + 4;
		return;
	}
	if ((hs == SIGSEGV || hs == SIGBUS) && pc >= (uint64_t)lx_copy && pc < (uint64_t)lx_copy_end) {
		uc->uc_mcontext->__ss.__x[0] = (uint64_t)-14;
		uc->uc_mcontext->__ss.__pc = uc->uc_mcontext->__ss.__lr;
		return;
	}
	// lxk itself touched guest memory for a syscall, and there is none: the call fails with EFAULT, as on Linux. It goes
	// on in lxk_efault; what the call held by then would stay so (hence lx_copy)
	if ((hs == SIGSEGV || hs == SIGBUS) && t && t->in_sys == 1 && !(pc >= (uint64_t)lx_asm_begin && pc < (uint64_t)lx_asm_end)) {
		LOG("[lxk %d/%d] syscall %lld: bad address %p (pc lxk_syscall%+lld)", lx_getpid(), t->tid, (long long)t->sc[0],
		    si->si_addr, (long long)(pc - (uint64_t)lxk_syscall));
#ifdef LX_LOCKCHECK
		if (lx_locks()->n) LOG("[lxk] BUG: syscall %lld: a bad address with %d locked (%s)", (long long)t->sc[0], lx_locks()->n, lx_locks()->at);
#endif
		uc->uc_mcontext->__ss.__sp = t->pad[0] - LX_FRAME;
		uc->uc_mcontext->__ss.__pc = (uint64_t)lxk_efault;
		return;
	}
	struct lk_sinfo fault = {.a = (uint64_t)si->si_addr};
	int sig = t && in_guest_code(t, pc) ? fault_sig(hs, uc, fault.a, &fault.code) : linux_sig(hs);
	if (t && sig && t->pt && in_guest_code(t, pc)) {  // a fault's signal-delivery stop; suppressed: it faults again
		from_darwin(uc, t, &in);
		if (!(sig = lx_pt_signal(t, sig, &fault, in.regs, in.fp.v))) return;
	}
	if (t && sig && in_guest_code(t, pc)) {
		pthread_mutex_lock(&act_lock);
		uint64_t h = acts_of(t)[sig].handler;
		pthread_mutex_unlock(&act_lock);
		if (h > SIG_IGN_ && !(t->blocked & BIT(sig))) {
			if (lx_strace)
				LOG("[lxk] tid %d: signal %d to guest handler: addr %p pc %#llx insn %08x sp %#llx", t->tid, sig, si->si_addr,
				    (unsigned long long)pc, *(const uint32_t *)pc, (unsigned long long)uc->uc_mcontext->__ss.__sp);
			const struct lx_vma *fv = lx_strace ? lx_vm_find((uint64_t)si->si_addr) : NULL;
			if (fv) LOG("[lxk]   in mapping %#llx-%#llx kind %d prot %d %s+%#llx", (unsigned long long)fv->start,
			            (unsigned long long)fv->end, fv->kind, fv->prot, fv->path ? fv->path : "(anon)",
			            (unsigned long long)((uint64_t)si->si_addr - fv->start + (uint64_t)fv->off));
			const struct lx_vma *pcv = lx_strace ? lx_vm_find(pc) : NULL;
			if (pcv) LOG("[lxk]   pc in %s+%#llx, lr %#llx, x14 %#llx x12 %#llx", pcv->path ? pcv->path : "(anon)",
			             (unsigned long long)(pc - pcv->start + (uint64_t)pcv->off), (unsigned long long)uc->uc_mcontext->__ss.__lr,
			             (unsigned long long)uc->uc_mcontext->__ss.__x[14], (unsigned long long)uc->uc_mcontext->__ss.__x[12]);
			from_darwin(uc, t, &in);
			in.fault_address = fault.a;
			memcpy(in.reserved + sizeof in.fp, (uint64_t[]){0x45535201ull | 16ull << 32, uc->uc_mcontext->__es.__esr}, 16);  // esr_context
			setup_frame(t, sig, &in, &fault, &out);
			to_darwin(uc, &out);
			return;
		}
	}
	LOG("[lxk] %s fault: signal %d at %p, tid %d, pc %#llx (asm%+lld) lr %#llx (asm%+lld) sp %#llx", t && in_guest_code(t, pc) ? "guest" : "lxk",
	    hs, si->si_addr, t ? t->tid : -1, (unsigned long long)pc, (long long)(pc - (uint64_t)lx_asm_begin),
	    (unsigned long long)uc->uc_mcontext->__ss.__lr, (long long)(uc->uc_mcontext->__ss.__lr - (uint64_t)lx_asm_begin),
	    (unsigned long long)uc->uc_mcontext->__ss.__sp);
	const struct lx_vma *v = lx_vm_find((uint64_t)si->si_addr);
	if (v) LOG("[lxk]   fault address in mapping %#llx-%#llx kind %d prot %d %s+%#llx", (unsigned long long)v->start,
	           (unsigned long long)v->end, v->kind, v->prot, v->path ? v->path : "(anon)",
	           (unsigned long long)((uint64_t)si->si_addr - v->start + (uint64_t)v->off));
	const struct lx_vma *pv = lx_vm_find(uc->uc_mcontext->__ss.__pc);
	if (pv && (pv->prot & 1)) LOG("[lxk]   insn at pc %08x, pc in %s+%#llx", *(const uint32_t *)uc->uc_mcontext->__ss.__pc,
	                              pv->path ? pv->path : "(anon)",
	                              (unsigned long long)(uc->uc_mcontext->__ss.__pc - pv->start + (uint64_t)pv->off));
	else LOG("[lxk]   fault address outside every mapping");
	{
		const uint64_t *x = uc->uc_mcontext->__ss.__x;
		char b[640];
		int k = 0;
		for (int i = 0; i < 29; i++) k += snprintf(b + k, sizeof b - (size_t)k, " x%d %#llx", i, (unsigned long long)x[i]);
		LOG("[lxk]  %s x18slot %#llx", b, (unsigned long long)(t ? t->x18 : 0));
	}
	lx_vm_history((uint64_t)si->si_addr);
	lx_exit_group(-1000 - (sig ? sig : hs));
}

// Threads that run guest code must take lxk's host signals: GCD worker threads (an extension's request runs on
// one) block them, and a blocked KICK never interrupts the guest's blocking call.
void lx_signal_unblock_host(void) {
	sigset_t s;
	sigemptyset(&s);
	for (int i = 0; i < 6; i++) sigaddset(&s, hosts[i]);
	pthread_sigmask(SIG_UNBLOCK, &s, NULL);
}

void lx_signal_reset(void) { memset(acts, 0, sizeof acts); stop_sig = 0; cont_gen = post_gen = 0; flush(); }  // a new guest tree (lxk_run); fork keeps its table

void lx_signal_init(void) {
	lx_signal_unblock_host();
	if (!again && semaphore_create(mach_task_self(), &again, SYNC_POLICY_FIFO, 0) == KERN_SUCCESS) {
		pthread_t th;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		pthread_create(&th, &at, rekick, NULL);
		pthread_attr_destroy(&at);
	}
	static __thread uint8_t altstk[64 << 10];
	stack_t as = {.ss_sp = altstk, .ss_size = sizeof altstk};
	sigaltstack(&as, NULL);
	// No host SA_RESTART: KICK must interrupt blocking host calls (EINTR) so the guest sees its signal; the guest's
	// SA_RESTART is restart_pc's.
	struct sigaction sa = {.sa_sigaction = on_host_signal};
	sigemptyset(&sa.sa_mask);
	for (int i = 0; i < 6; i++) {  // NODEFER: lx_copy in the handler; Darwin repeats a fault whose signal is blocked for ever
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK | (hosts[i] == KICK ? 0 : SA_NODEFER);
		sigaction(hosts[i], &sa, &old[i]);
	}
	signal(SIGPIPE, SIG_IGN);  // EPIPE comes back from the host call; lxk raises the guest's SIGPIPE itself
}

// KICK keeps lxk's handler: other host threads (kernel connection reader, child watchers, timers, a thread's
// exit_group) may still send it to a thread of the ending guest, and Darwin's default for SIGUSR2 terminates the
// process (a child died with signal 31 instead of its exit status). The handler ignores it once lx_exiting is set.
void lx_signal_fini(void) {
	for (int i = 0; i < 6; i++) if (hosts[i] != KICK) sigaction(hosts[i], &old[i], NULL);
}

long sys_signal(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	struct lx_thread *t = lx_self();
	uint64_t *a = r->x;
	switch (nr) {
	case 134: {  // rt_sigaction(sig, act, oact, sigsetsize)
		int sig = (int)a[0];
		if (sig < 1 || sig > 64 || a[3] != 8) return -22;
		if (a[1] && (sig == 9 || sig == 19)) return -22;
		struct l_sigaction nw = {0}, was;
		if (a[1]) memcpy(&nw, (const void *)a[1], sizeof nw);
		pthread_mutex_lock(&act_lock);
		struct l_sigaction *ac = acts_of(t);
		was = ac[sig];
		if (a[1]) { ac[sig] = nw; ac[sig].mask &= ~UNBLOCKABLE; }
		int ignored = a[1] && (ac[sig].handler == SIG_IGN_ || (ac[sig].handler == SIG_DFL_ && default_ignores(sig)));
		int raise_held = !t->vfork && (held & BIT(sig)) && ac[sig].handler != SIG_IGN_;
		if (raise_held) held &= ~BIT(sig);
		if (!in_fork_window()) held = 0;
		struct lk_sinfo hs = held_si[sig];
		pthread_mutex_unlock(&act_lock);
		if (ignored) lx_signal_discard(BIT(sig));  // an ignored disposition discards pending
		if (raise_held) lx_signal_send(NULL, sig, &hs);
		if (a[2]) memcpy((void *)a[2], &was, sizeof was);
		return 0;
	}
	case 135: {  // rt_sigprocmask(how, set, oset, sigsetsize)
		uint64_t old = t->blocked;
		if (a[3] != 8) return -22;
		if (a[1]) {
			uint64_t s = *(const uint64_t *)a[1];
			switch ((int)a[0]) {
			case 0: t->blocked |= s; break;
			case 1: t->blocked &= ~s; break;
			case 2: t->blocked = s; break;
			default: return -22;
			}
			t->blocked &= ~UNBLOCKABLE;
			if (t->blocked & ~old) lx_signal_retarget(t, t->blocked & ~old);
		}
		if (a[2]) *(uint64_t *)a[2] = old;
		return 0;
	}
	case 136: if (a[1] > 8) return -22; *(uint64_t *)a[0] = pending_of(t) & t->blocked; return 0;  // rt_sigpending
	case 133: {  // rt_sigsuspend(mask, sigsetsize): wait for a deliverable signal, then EINTR (handler runs on return)
		if (a[1] != 8) return -22;
		uint64_t m = *(const uint64_t *)a[0] & ~UNBLOCKABLE;
		t->saved_mask = t->blocked;
		t->saved_mask_valid = 1;
		t->blocked = m;
		// shortcut: 1 ms polling; KICK also cuts the sleep short. Replace with a per-thread semaphore if it shows up.
		while (!lx_signal_deliverable(t)) {
			struct timespec ts = {0, 1000000};
			nanosleep(&ts, NULL);
		}
		return -4;
	}
	case 137: {  // rt_sigtimedwait(set, info, timeout, sigsetsize): take a pending signal of set without its handler
		if (a[3] != 8) return -22;
		uint64_t set = *(const uint64_t *)a[0] & ~UNBLOCKABLE;
		const struct timespec *to = (const struct timespec *)a[2];
		struct timespec now, end = {0, 0};
		if (to && (to->tv_sec < 0 || to->tv_nsec < 0 || to->tv_nsec >= 1000000000)) return -22;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (to) { end.tv_sec = now.tv_sec + to->tv_sec; end.tv_nsec = now.tv_nsec + to->tv_nsec; }
		// shortcut: 1 ms polling as rt_sigsuspend (KICK cuts the sleep short)
		for (;;) {
			struct lk_sinfo si;
			int sig = take(t, set, &si);
			if (sig) {
				struct l_siginfo i;
				fill_info(&i, sig, &si);
				if (a[1]) memcpy((void *)a[1], &i, sizeof i);
				return sig;
			}
			if (lx_signal_deliverable(t)) return -4;  // another signal: EINTR, its handler runs
			clock_gettime(CLOCK_MONOTONIC, &now);
			if (to && (now.tv_sec - end.tv_sec) * 1000000000LL + (now.tv_nsec - end.tv_nsec) >= 0) return -11;
			struct timespec ts = {0, 1000000};
			nanosleep(&ts, NULL);
		}
	}
	case 132: {  // sigaltstack(ss, old_ss)
		if (a[1]) {
			uint64_t *o = (uint64_t *)a[1];
			o[0] = t->ss_sp;
			int on = t->ss_size && r->sp > t->ss_sp && r->sp <= t->ss_sp + t->ss_size;
			((int32_t *)o)[2] = t->ss_size ? on : 2;  // SS_ONSTACK / SS_DISABLE
			o[2] = t->ss_size;
		}
		if (a[0]) {
			const uint64_t *n = (const uint64_t *)a[0];
			if (t->ss_size && r->sp > t->ss_sp && r->sp <= t->ss_sp + t->ss_size) return -1;  // EPERM: on the stack
			int fl = ((const int32_t *)n)[2] & 0x7fffffff;  // SS_AUTODISARM. shortcut: no difference is made
			if (fl > 2) return -22;
			if (fl == 2) { t->ss_sp = t->ss_size = 0; t->ss_flags = 2; return 0; }
			if (n[2] < 5120) return -12;  // arm64's MINSIGSTKSZ
			t->ss_sp = n[0]; t->ss_size = n[2]; t->ss_flags = 0;
		}
		return 0;
	}
	case 139: return sys_rt_sigreturn(t, r);
	case 129: {  // kill(pid, sig)
		long pid = (long)(int)a[0];
		int sig = (int)a[1];
		if (sig < 0 || sig > 64) return -22;
		if (pid != lx_getpid() && (pid <= 0 || t->vfork || !lx_find_thread((int)pid))) return lk_kill((int)pid, sig);  // other processes / groups: kernel server
		if (!sig) return 0;
		struct lk_sinfo si = from_self(0 /* SI_USER */);
		return lx_signal_send(t->vfork ? t : NULL, sig, &si);  // a vfork child's own: not the parent's
	}
	case 130: case 131: {  // tkill(tid, sig), tgkill(tgid, tid, sig)
		int tid = (int)(nr == 130 ? a[0] : a[1]), sig = (int)(nr == 130 ? a[1] : a[2]);
		if (sig < 0 || sig > 64 || tid <= 0 || (nr == 131 && (int)a[0] <= 0)) return -22;
		struct lk_sinfo si = from_self(-6 /* SI_TKILL */);
		struct lx_thread *d = lx_find_thread(tid);
		if (!d) {
			// shortcut: of another process only the main thread is known (tid == pid), signalled as the process
			if ((nr == 131 && (int)a[0] != tid) || tid == lx_getpid()) return -3;
			return lk_sigqueue(tid, sig, &si);
		}
		return sig ? lx_signal_send(d, sig, &si) : 0;
	}
	case 138: case 240: {  // rt_sigqueueinfo(tgid, sig, uinfo), rt_tgsigqueueinfo(tgid, tid, sig, uinfo)
		int pid = (int)a[0], tid = (int)(nr == 138 ? a[0] : a[1]), sig = (int)(nr == 138 ? a[1] : a[2]);
		const struct l_siginfo *ui = (const struct l_siginfo *)(nr == 138 ? a[2] : a[3]);
		if (nr == 138 && pid > 0 && !t->vfork && lx_find_thread(pid)) pid = tid = lx_getpid();  // any thread stands for its process
		if (nr == 240 && (pid <= 0 || tid <= 0)) return -22;
		// only queued codes may be made up for another process (not kill's, the kernel's or tgkill's)
		if ((ui->code >= 0 || ui->code == -6) && pid != lx_getpid()) return -1;
		if (sig < 0 || sig > 64) return -22;
		if (pid <= 0) return -3;
		struct lk_sinfo si = {.code = ui->code, .a = ui->a, .b = ui->b};
		if (pid != lx_getpid()) {
			if (tid != pid) return -3;  // shortcut: as tgkill
			return lk_sigqueue(pid, sig, &si);
		}
		struct lx_thread *d = nr == 240 ? lx_find_thread(tid) : t->vfork ? t : NULL;
		if (nr == 240 && !d) return -3;
		return sig ? lx_signal_send(d, sig, &si) : 0;
	}
	}
	*handled = 0;
	return 0;
}
