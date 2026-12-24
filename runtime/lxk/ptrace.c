// ptrace, far enough for `strace -f`: attach / seize / traceme, syscall stops, signal-delivery, group and event
// stops, registers and memory. The kernel server (kernel.c) knows who traces whom and keeps the wait statuses; a
// tracee that stops makes a socket pair, gives the server one end, and serves the tracer's requests on the other
// until it is resumed (only the tracee can read its own registers and memory).
// No breakpoints or single steps: code pages are never writable (iOS), so POKETEXT there is EIO, as SINGLESTEP is.
// shortcut: registers changed at a signal-delivery stop only reach a handler's frame; a thread other than the main
// one that execs is not followed; no seccomp stops.
#include "lxk.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define SIGTRAP_ 5
#define SIGKILL_ 9
#define SIGCONT_ 18
#define SIGSTOP_ 19
#define O_SYSGOOD 1
#define O_EXIT 0x40
#define O_EXEC 0x10
#define O_ALL 0x3000ff
enum { EV_FORK = 1, EV_VFORK, EV_CLONE, EV_EXEC, EV_EXITING = 6, EV_STOP = 128 };
enum { INFO_NONE, INFO_ENTRY, INFO_EXIT };

struct pt_regs { uint64_t x[31], sp, pc, pstate; };  // struct user_pt_regs
struct pt_fp { uint8_t v[512]; uint32_t fpsr, fpcr, pad[2]; };  // struct user_fpsimd_state
#define PT_DATA 65536  // most data of one request
struct lx_pt {
	int tid, seized;
	uint32_t opts;
	int to_syscall;  // resumed with PTRACE_SYSCALL
	_Atomic int intr, dead;
	uint64_t msg;    // PTRACE_GETEVENTMSG
	// of the stop in effect
	struct lk_sinfo si;
	int signo, op;
	uint64_t nr, args[6];
	int64_t rval;
	uint8_t *data;   // of a request, from the first stop on
	struct lx_pt *old;  // what a new tracer found here: the thread may still look at it, so it goes with this one
};
void lx_pt_free(struct lx_pt *p) {
	for (struct lx_pt *o; p; p = o) o = p->old, free(p->data), free(p);
}

// t->pt is set by the kernel connection's thread (lx_pt_on) or by t; only t drops it, under this lock
static pthread_mutex_t ptl = PTHREAD_MUTEX_INITIALIZER;
static void forget(struct lx_thread *t, int only_dead) {
	pthread_mutex_lock(&ptl);
	struct lx_pt *p = t->pt;
	if (p && only_dead && !atomic_load(&p->dead)) p = NULL;  // a new tracer's by now
	if (p) t->pt = NULL;
	pthread_mutex_unlock(&ptl);
	lx_pt_free(p);
}
// Requests on the channel; data of len bytes follows a write and a successful read
enum { C_GETREGS = 1, C_SETREGS, C_READ, C_WRITE, C_GETSIGINFO, C_SETSIGINFO, C_GETMASK, C_SETMASK, C_EVENTMSG, C_SYSINFO,
       C_OPTIONS, C_RESUME, C_DETACH };
struct pt_msg { int32_t op, arg; uint64_t addr, len; int64_t ret; };

static int io_all(int s, void *p, size_t n, int out) {
	while (n) {
		ssize_t k = out ? send(s, p, n, 0) : recv(s, p, n, 0);
		if (k < 0 && errno == EINTR && !atomic_load(&lx_exiting)) continue;
		if (k <= 0) return -1;
		p = (char *)p + k, n -= (size_t)k;
	}
	return 0;
}

// The tracee's memory, a page at a time: not mapped (or not writable) is EIO, never a fault. write_ 2 (POKEDATA): also
// into private memory that is read-only to the tracee
static long mem_io(uint64_t addr, uint8_t *b, size_t n, int write_) {
	size_t done = 0;
	while (done < n) {
		size_t k = 0x4000 - ((addr + done) & 0x3fff);
		if (k > n - done) k = n - done;
		int p = lx_vm_prot(addr + done);
		if (p < 0 || !(p & (write_ ? 2 : 1))) {
			if (p < 0 || write_ != 2 || lx_vm_poke(addr + done, b + done, k)) break;
		} else if (write_) memcpy((void *)(addr + done), b + done, k);
		else memcpy(b + done, (void *)(addr + done), k);
		done += k;
	}
	return done ? (long)done : -5;
}

// One request. -> -1 go on, else resumed: the signal to deliver
static int serve(struct lx_thread *t, int s, struct pt_regs *g, struct pt_fp *fp, int *listen) {
	struct lx_pt *p = t->pt;
	struct pt_msg m;
	uint8_t *data = p->data;
	if (io_all(s, &m, sizeof m, 0) || m.len > PT_DATA) goto gone;
	if ((m.op == C_WRITE || m.op == C_SETREGS || m.op == C_SETSIGINFO || m.op == C_SETMASK) && io_all(s, data, m.len, 0)) goto gone;
	size_t out = 0;
	m.ret = 0;
	switch (m.op) {
	case C_GETREGS: case C_SETREGS: {  // arg: the note type
		int call = (int)p->nr;
		uint64_t tls = t->tp;
		void *r = m.arg == 1 ? (void *)g : m.arg == 2 ? (void *)fp : m.arg == 0x404 ? (void *)&call : m.arg == 0x401 ? (void *)&tls : NULL;
		size_t size = m.arg == 1 ? sizeof *g : m.arg == 2 ? sizeof *fp : m.arg == 0x404 ? 4 : 8;
		if (!r) { m.ret = -22; break; }
		size_t n = m.len < size ? m.len : size;
		if (m.op == C_GETREGS) memcpy(data, r, out = n);
		else {
			memcpy(r, data, n);
			if (m.arg == 0x404) p->nr = (uint64_t)(int64_t)call;
			if (m.arg == 0x401) t->tp = tls;
		}
		m.ret = (int64_t)n;
		break;
	}
	case C_READ: {
		long k = mem_io(m.addr, data, m.arg < 0 ? 0 : m.arg < PT_DATA ? (size_t)m.arg : PT_DATA, 0);
		m.ret = k;
		if (k > 0) out = (size_t)k;
		break;
	}
	case C_WRITE: m.ret = mem_io(m.addr, data, m.len, m.arg ? 2 : 1); break;
	case C_GETSIGINFO: {
		if (!p->signo) { m.ret = -22; break; }  // a group stop
		memset(data, 0, 128);
		memcpy(data, &p->signo, 4);
		memcpy(data + 8, &p->si.code, 4);
		memcpy(data + 16, &p->si.a, 8);
		memcpy(data + 24, &p->si.b, 8);
		out = 128;
		break;
	}
	case C_SETSIGINFO:
		memcpy(&p->si.code, data + 8, 4);
		memcpy(&p->si.a, data + 16, 8);
		memcpy(&p->si.b, data + 24, 8);
		break;
	case C_GETMASK: memcpy(data, &t->blocked, out = 8); break;
	case C_SETMASK: memcpy(&t->blocked, data, 8); t->blocked &= ~(1ull << 8 | 1ull << 18); break;
	case C_EVENTMSG: memcpy(data, &p->msg, out = 8); break;
	case C_SYSINFO: {  // struct ptrace_syscall_info
		memset(data, 0, 88);
		data[0] = (uint8_t)p->op;
		uint32_t arch = 0xc00000b7;  // AUDIT_ARCH_AARCH64
		memcpy(data + 4, &arch, 4);
		memcpy(data + 8, &g->pc, 8);
		memcpy(data + 16, &g->sp, 8);
		out = 24;
		if (p->op == INFO_ENTRY) memcpy(data + 24, &p->nr, 8), memcpy(data + 32, p->args, 48), out = 80;
		if (p->op == INFO_EXIT) memcpy(data + 24, &p->rval, 8), data[32] = p->rval < 0 && p->rval >= -4095, out = 33;
		break;
	}
	case C_OPTIONS: p->opts = (uint32_t)m.arg; break;
	case C_RESUME:  // arg: the signal; addr: 1 PTRACE_SYSCALL, 2 PTRACE_LISTEN
		if (m.addr == 2) *listen = 1;
		else { p->to_syscall = m.addr == 1; return m.arg; }
		break;
	case C_DETACH: {  // answered once it is done: another tracer may come right after
		int sig = m.arg;
		forget(t, 0);
		m.len = 0;
		io_all(s, &m, sizeof m, 1);
		return sig;
	}
	}
	m.len = out;
	if (io_all(s, &m, sizeof m, 1) || (out && io_all(s, data, out, 1))) goto gone;
	return -1;
gone:  // the tracer's side went: detached
	forget(t, 0);
	return 0;
}

// Stops the calling thread with wait status `status` until the tracer resumes it -> the signal to deliver (dflt if
// there was no tracer any more, or SIGKILL came).
static int stop(struct lx_thread *t, int status, struct pt_regs *g, struct pt_fp *fp, int dflt) {
	struct lx_pt *p = t->pt;
	int group = status >> 16 == EV_STOP && (status >> 8 & 0xff) != SIGTRAP_, listen = 0;
again:;
	int sv[2];
	if (!p->data && !(p->data = malloc(PT_DATA))) return dflt;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return dflt;
	long e = lk_ptrace(LX_PT_STOP, p->tid, status, sv[1]);
	close(sv[1]);
	if (e) { close(sv[0]); forget(t, 0); return dflt; }
	lx_signal_traced_stop(t, 1);
	int sig = -1;
	while (sig < 0) {
		// listening: the tracer has let go of its end, and there is nothing to serve
		struct pollfd pf = {.fd = listen ? -1 : sv[0], .events = POLLIN};
		int v = poll(&pf, 1, listen ? 10 : 100);
		if (lx_signal_pending() & 1ull << (SIGKILL_ - 1) || atomic_load(&lx_exiting)) { sig = dflt; break; }
		if (listen && group && lx_signal_pending() & 1ull << (SIGCONT_ - 1)) {  // the group stop ended
			close(sv[0]);
			status = SIGTRAP_ << 8 | 0x7f | EV_STOP << 16;
			group = listen = 0;
			p->signo = 0, p->op = INFO_NONE;
			goto again;
		}
		if (listen) {
			if (atomic_load(&p->dead)) { forget(t, 1); sig = dflt; break; }  // shortcut: it runs on, though the group stop lasts
			if (atomic_exchange(&p->intr, 0)) { close(sv[0]); listen = 0; goto again; }  // PTRACE_INTERRUPT: it stops anew
		}
		if (v > 0) sig = serve(t, sv[0], g, fp, &listen);
	}
	lx_signal_traced_stop(t, 0);
	close(sv[0]);
	return sig;
}

static void from_frame(struct pt_regs *g, struct pt_fp *fp, const struct lx_regs *r, int leaving) {
	memcpy(g->x, r->x, sizeof g->x);
	g->x[7] = (uint64_t)leaving;  // arm64 tells the tracer which side of the call this is
	g->sp = r->sp, g->pc = r->pad, g->pstate = r->nzcv;
	memcpy(fp->v, LX_REGS_V(r), 512);
	fp->fpsr = fp->fpcr = fp->pad[0] = fp->pad[1] = 0;
}
static void to_frame(struct lx_regs *r, const struct pt_regs *g, const struct pt_fp *fp) {
	uint64_t x7 = r->x[7];
	memcpy(r->x, g->x, sizeof g->x);
	r->x[7] = x7;
	r->nzcv = g->pstate & 0xf0000000u;
	memcpy(LX_REGS_V(r), fp->v, 512);
}

static int alive(struct lx_thread *t) {
	if (t->pt && atomic_load(&t->pt->dead)) forget(t, 1);
	return t->pt != NULL;
}
static void killed(struct lx_thread *t) {
	if (lx_signal_pending() & 1ull << (SIGKILL_ - 1)) lx_exit_group(-1000 - SIGKILL_);
}

// A stop inside a system call (frame r)
static int frame_stop(struct lx_thread *t, struct lx_regs *r, int status, int leaving) {
	struct pt_regs g;
	struct pt_fp fp;
	from_frame(&g, &fp, r, leaving);
	int sig = stop(t, status, &g, &fp, 0);
	to_frame(r, &g, &fp);
	killed(t);
	return sig;
}
static void event(struct lx_thread *t, struct lx_regs *r, int ev, uint64_t msg) {
	t->pt->msg = msg;
	t->pt->op = INFO_NONE;
	t->pt->signo = SIGTRAP_;
	t->pt->si = (struct lk_sinfo){.code = SIGTRAP_ | ev << 8, .a = (uint32_t)t->pt->tid};
	frame_stop(t, r, SIGTRAP_ << 8 | 0x7f | ev << 16, 1);
}
static void syscall_stop(struct lx_thread *t, struct lx_regs *r, int op) {
	struct lx_pt *p = t->pt;
	p->op = op;
	p->signo = SIGTRAP_;
	p->si = (struct lk_sinfo){.code = p->opts & O_SYSGOOD ? SIGTRAP_ | 0x80 : SIGTRAP_, .a = (uint32_t)p->tid};
	int sig = frame_stop(t, r, (p->opts & O_SYSGOOD ? SIGTRAP_ | 0x80 : SIGTRAP_) << 8 | 0x7f, op == INFO_EXIT);
	if (sig) lx_signal_thread(t, sig);
}

// Before a traced thread's system call. -> 1: the tracer skipped it, r->x[0] is its result
int lx_pt_enter(struct lx_thread *t, struct lx_regs *r) {
	if (!alive(t)) return 0;
	int nr = (int)r->x[8];
	if ((nr == 93 || nr == 94) && t->pt->opts & O_EXIT) event(t, r, EV_EXITING, (r->x[0] & 0xff) << 8);
	if (!alive(t) || !t->pt->to_syscall) return 0;
	struct lx_pt *p = t->pt;
	p->nr = r->x[8];
	memcpy(p->args, r->x, sizeof p->args);
	uint64_t x0 = r->x[0];
	syscall_stop(t, r, INFO_ENTRY);
	if (!(p = t->pt)) return 0;
	if ((int64_t)p->nr != nr) r->x[8] = p->nr;  // NT_ARM_SYSTEM_CALL; else the tracer's x8
	if ((int)r->x[8] != -1) return 0;
	if (r->x[0] == x0) r->x[0] = (uint64_t)-38;
	if (alive(t) && t->pt->to_syscall) {
		t->pt->rval = (int64_t)r->x[0];
		syscall_stop(t, r, INFO_EXIT);
	}
	return 1;
}

// After it: the tracer sees and may change the result
long lx_pt_leave(struct lx_thread *t, struct lx_regs *r, long v) {
	if (!alive(t) || !t->pt->to_syscall) return v;
	uint64_t x0 = r->x[0];
	r->x[0] = (uint64_t)v;
	t->pt->rval = v;
	syscall_stop(t, r, INFO_EXIT);
	v = (long)r->x[0];
	r->x[0] = x0;  // a restart needs the first argument
	return v;
}

// The thread is about to get signal sig -> the one it gets (0: none)
int lx_pt_signal(struct lx_thread *t, int sig, struct lk_sinfo *si, void *regs, const void *v) {
	if (!alive(t) || sig == SIGKILL_) return sig;
	struct lx_pt *p = t->pt;
	struct pt_fp fp = {0};
	struct pt_regs g;
	memcpy(&g, regs, sizeof g);
	memcpy(fp.v, v, 512);
	p->signo = sig, p->si = *si, p->op = INFO_NONE;
	int out = stop(t, sig << 8 | 0x7f, &g, &fp, sig);
	if (t->pt && out == sig) *si = t->pt->si;
	else if (out != sig) *si = (struct lk_sinfo){.code = 0, .a = (uint32_t)lx_getpid()};
	memcpy(regs, &g, sizeof g);
	return out;
}

// PTRACE_INTERRUPT arrived
void lx_pt_interrupted(struct lx_thread *t, void *regs, const void *v) {
	if (!alive(t) || !atomic_exchange(&t->pt->intr, 0)) return;
	struct pt_fp fp = {0};
	struct pt_regs g;
	memcpy(&g, regs, sizeof g);
	memcpy(fp.v, v, 512);
	t->pt->signo = SIGTRAP_, t->pt->op = INFO_NONE;
	t->pt->si = (struct lk_sinfo){.code = SIGTRAP_ | EV_STOP << 8};
	int sig = stop(t, SIGTRAP_ << 8 | 0x7f | EV_STOP << 16, &g, &fp, 0);
	memcpy(regs, &g, sizeof g);
	if (sig) lx_signal_thread(t, sig);
}
int lx_pt_wants(const struct lx_thread *t) { return t->pt && atomic_load(&t->pt->intr); }

// A traced thread's stop signal takes effect: a group stop, which the tracer ends (or LISTENs through)
void lx_pt_group_stop(struct lx_thread *t, int sig, void *regs, const void *v) {
	if (!alive(t)) return;
	struct pt_fp fp = {0};
	struct pt_regs g;
	memcpy(&g, regs, sizeof g);
	memcpy(fp.v, v, 512);
	t->pt->signo = 0, t->pt->op = INFO_NONE;
	int out = stop(t, sig << 8 | 0x7f | (t->pt->seized ? EV_STOP << 16 : 0), &g, &fp, 0);
	if (out && out != sig) lx_signal_thread(t, out);
}

void lx_pt_send_detach(int s) {  // server: the tracer is gone while the tracee waits
	struct pt_msg m = {C_DETACH, 0, 0, 0, 0};
	(void)!send(s, &m, sizeof m, LX_SEND_NOW);
}

// ---- becoming traced ----
static struct lx_pt *pt_new(int tid, int flags, uint32_t opts) {
	struct lx_pt *p = calloc(1, sizeof *p);
	if (p) p->tid = tid, p->seized = !!(flags & LX_PT_SEIZED), p->opts = opts;
	return p;
}

// The server attached a tracer to thread tid of this process (flags: LX_PT_*)
void lx_pt_on(int tid, int flags, uint32_t opts) {
	struct lx_thread *t = tid == lx_pid ? lx_main_thread : lx_find_thread(tid);
	if (!t || t->vfork) return;
	struct lx_pt *p = pt_new(tid, flags, opts);
	if (!p) return;
	pthread_mutex_lock(&ptl);
	p->old = t->pt;  // (a dead one)
	t->pt = p;
	pthread_mutex_unlock(&ptl);
	if (flags & LX_PT_ATTACH) {
		struct lk_sinfo si = {.code = 0};
		lx_signal_send(t, SIGSTOP_, &si);
	}
}
void lx_pt_off(int tid) {
	struct lx_thread *t = tid == lx_pid ? lx_main_thread : lx_find_thread(tid);
	pthread_mutex_lock(&ptl);
	if (t && t->pt) atomic_store(&t->pt->dead, 1);  // the thread frees it
	pthread_mutex_unlock(&ptl);
}
void lx_pt_interrupt(int tid) {
	struct lx_thread *t = tid == lx_pid ? lx_main_thread : lx_find_thread(tid);
	pthread_mutex_lock(&ptl);
	int on = t && t->pt;
	if (on) atomic_store(&t->pt->intr, 1);
	pthread_mutex_unlock(&ptl);
	if (!on) return;
	lx_kick_thread(t);
	lx_futex_kick();
}

// fork / vfork / clone by a traced thread (ev: LX_PT_FORK...): the child's tracing state, NULL if it is not followed
struct lx_pt *lx_pt_child(struct lx_thread *t, int child, int ev) {
	if (!alive(t)) return NULL;
	long f = lk_ptrace(LX_PT_CHILD, t->pt->tid, child | (long)ev << 32, -1);
	return f > 0 ? pt_new(child, (int)f & LX_PT_SEIZED, t->pt->opts) : NULL;
}
void lx_pt_forked(struct lx_thread *t, struct lx_regs *r, int ev, int child) {  // the parent's event stop
	if (alive(t)) event(t, r, ev, (uint64_t)child);
}
// A new tracee's first stop, before it runs guest code
void lx_pt_first_stop(struct lx_thread *t, struct lx_regs *r) {
	if (!alive(t)) return;
	int sig = t->pt->seized ? SIGTRAP_ : SIGSTOP_;
	t->pt->signo = sig, t->pt->op = INFO_NONE;
	t->pt->si = (struct lk_sinfo){.code = t->pt->seized ? SIGTRAP_ | EV_STOP << 8 : 0};
	frame_stop(t, r, sig << 8 | 0x7f | (t->pt->seized ? EV_STOP << 16 : 0), 1);
}

// execve went through: the exec stop, then the call's exit stop. entry, sp: where the new image starts
void lx_pt_exec(struct lx_thread *t, uint64_t entry, uint64_t sp) {
	if (!alive(t)) return;
	static __thread struct { struct lx_regs r; uint8_t q[512]; } f;
	memset(&f, 0, sizeof f);
	f.r.sp = sp, f.r.pad = entry, f.r.x[8] = 221;
	if (t->pt->opts & O_EXEC) event(t, &f.r, EV_EXEC, (uint64_t)t->pt->tid);
	else if (!t->pt->seized) lx_signal_thread(t, SIGTRAP_);
	if (alive(t) && t->pt->to_syscall) t->pt->nr = 221, t->pt->rval = 0, syscall_stop(t, &f.r, INFO_EXIT);
}

// A new process: is it traced (the server said so when it connected)? -> LX_PT_FIRST: it owes a first stop
int lx_pt_start(struct lx_thread *t) {
	uint32_t opts = 0;
	int f = lk_traced(&opts);
	if (!f || t->pt) return 0;  // (attached to since)
	t->pt = pt_new(lx_pid, f, opts);
	if (!t->pt) return 0;
	if (f & LX_PT_INTR) atomic_store(&t->pt->intr, 1);
	if (f & LX_PT_ATTACH) {
		struct lk_sinfo si = {.code = 0};
		lx_signal_send(t, SIGSTOP_, &si);
	}
	return f & LX_PT_FIRST;
}

void lx_pt_thread_gone(struct lx_thread *t, int status) {
	if (!t->pt) return;
	if (!atomic_load(&t->pt->dead)) lk_ptrace(LX_PT_EXITED, t->pt->tid, lx_wait_status(status), -1);
	forget(t, 0);
}

// ---- the tracer's side ----
// One request to stopped tracee pid. out / in: data sent with it / room for the reply's
static long ask(int pid, int op, int arg, uint64_t addr, const void *out, size_t nout, void *in, size_t nin) {
	int s = -1;
	long e = lk_ptrace(LX_PT_GET, pid, 0, -1);
	if (e < 0) return e;
	s = (int)e;
	if (op == C_RESUME) lk_ptrace(LX_PT_RESUMED, pid, 0, -1);  // before the tracee can stop again
	struct pt_msg m = {op, arg, addr, out ? nout : nin, 0};
	long r = -3;
	if (!io_all(s, &m, sizeof m, 1) && (!out || !io_all(s, (void *)out, nout, 1))) {
		if (op == C_RESUME && addr != 2) r = 0;
		else if (!io_all(s, &m, sizeof m, 0) && m.len <= nin && (!m.len || !io_all(s, in, m.len, 0))) r = (long)m.ret;
		else if (m.len > nin) r = -5;
	}
	close(s);
	if (op == C_DETACH) lk_ptrace(LX_PT_DETACH, pid, 0, -1);  // after the tracee let go, or the next tracer finds it traced
	return r;
}

// process_vm_readv / writev on a tracee; -ESRCH: not one
long lx_pt_vm(int write_, int pid, const struct iovec *l, uint64_t nl, const struct iovec *m, uint64_t nm) {
	size_t total = 0, lo = 0, mo = 0;
	for (uint64_t i = 0, j = 0; i < nl && j < nm;) {
		if (lo == l[i].iov_len) { i++; lo = 0; continue; }
		if (mo == m[j].iov_len) { j++; mo = 0; continue; }
		size_t n = l[i].iov_len - lo < m[j].iov_len - mo ? l[i].iov_len - lo : m[j].iov_len - mo;
		if (n > 65536) n = 65536;
		uint8_t *mine = (uint8_t *)l[i].iov_base + lo;
		uint64_t theirs = (uint64_t)m[j].iov_base + mo;
		int p = lx_vm_prot((uint64_t)mine);
		long k = p < 0 || !(p & (write_ ? 1 : 2)) ? -14
		         : write_ ? ask(pid, C_WRITE, 0, theirs, mine, n, NULL, 0) : ask(pid, C_READ, (int)n, theirs, NULL, 0, mine, n);
		if (k <= 0) return total ? (long)total : k == -5 ? -14 : k;
		total += (size_t)k, lo += (size_t)k, mo += (size_t)k;
		if ((size_t)k < n) break;
	}
	return (long)total;
}

long sys_ptrace(struct lx_regs *r) {
	struct lx_thread *t = lx_self();
	long req = (long)r->x[0];
	int pid = (int)r->x[1];
	uint64_t addr = r->x[2], data = r->x[3];
	switch (req) {
	case 0: {  // TRACEME
		if (t->pt && !atomic_load(&t->pt->dead)) return -1;
		int tid = t->vfork ? lx_getpid() : t->tid;
		long e = lk_ptrace(LX_PT_TRACEME, tid, 0, -1);
		if (e) return e;
		forget(t, 0);
		t->pt = pt_new(tid, 0, 0);
		return 0;
	}
	case 16: case 0x4206: {  // ATTACH, SEIZE (data: options)
		if (req == 0x4206 && (addr || data & ~(uint64_t)O_ALL)) return -5;
		long e = lk_ptrace(LX_PT_DOATTACH, pid, (req == 16 ? LX_PT_ATTACH : LX_PT_SEIZED) | (long)(req == 16 ? 0 : data) << 8, -1);
		// traced from here on, as on Linux: its process has heard of it (0.1 s at most, one that hangs must not hang us)
		for (int i = 0; !e && i < 1000 && !lk_ptrace(LX_PT_ISON, pid, 0, -1); i++) usleep(100);
		return e;
	}
	case 8: return lk_ptrace(LX_PT_KILL, pid, 0, -1);
	case 0x4207: return lk_ptrace(LX_PT_INTERRUPT, pid, 0, -1);
	case 1: case 2: {  // PEEKTEXT, PEEKDATA: into *data
		uint64_t w = 0;
		long k = ask(pid, C_READ, 8, addr, NULL, 0, &w, 8);
		if (k < 0) return k;
		if (k != 8) return -5;
		*(uint64_t *)data = w;
		return 0;
	}
	case 4: case 5: {
		long k = ask(pid, C_WRITE, 1, addr, &data, 8, NULL, 0);
		return k < 0 ? k : k == 8 ? 0 : -5;
	}
	case 7: case 24:  // CONT, SYSCALL
		return data > 64 ? -5 : ask(pid, C_RESUME, (int)data, req == 24, NULL, 0, NULL, 0);
	case 0x4208: return ask(pid, C_RESUME, 0, 2, NULL, 0, NULL, 0);  // LISTEN
	case 17: return data > 64 ? -5 : ask(pid, C_DETACH, (int)data, 0, NULL, 0, NULL, 0);
	case 0x4200: {  // SETOPTIONS
		if (data & ~(uint64_t)O_ALL) return -22;
		long k = ask(pid, C_OPTIONS, (int)data, 0, NULL, 0, NULL, 0);
		if (!k) lk_ptrace(LX_PT_OPTIONS, pid, (long)data, -1);
		return k;
	}
	case 0x4201: { long k = ask(pid, C_EVENTMSG, 0, 0, NULL, 0, (void *)data, 8); return k < 0 ? k : 0; }
	case 0x4202: { long k = ask(pid, C_GETSIGINFO, 0, 0, NULL, 0, (void *)data, 128); return k < 0 ? k : 0; }
	case 0x4203: return ask(pid, C_SETSIGINFO, 0, 0, (const void *)data, 128, NULL, 0);
	case 0x420a: case 0x420b:  // GETSIGMASK, SETSIGMASK (addr: the size)
		if (addr != 8) return -22;
		if (req == 0x420b) return ask(pid, C_SETMASK, 0, 0, (const void *)data, 8, NULL, 0);
		return ask(pid, C_GETMASK, 0, 0, NULL, 0, (void *)data, 8);
	case 0x420e: {  // GET_SYSCALL_INFO (addr: the room) -> the size there is
		uint8_t b[88];
		long k = ask(pid, C_SYSINFO, 0, 0, NULL, 0, b, sizeof b);
		if (k < 0) return k;
		long n = b[0] == INFO_ENTRY ? 80 : b[0] == INFO_EXIT ? 33 : 24;
		memcpy((void *)data, b, addr < (uint64_t)n ? addr : (uint64_t)n);
		return n;
	}
	case 0x4204: case 0x4205: {  // GETREGSET, SETREGSET (addr: the note type; data: struct iovec)
		struct iovec *v = (struct iovec *)data;
		if (!v) return -14;
		size_t n = v->iov_len > 528 ? 528 : v->iov_len;
		long k = req == 0x4204 ? ask(pid, C_GETREGS, (int)addr, 0, NULL, 0, v->iov_base, n)
		                       : ask(pid, C_SETREGS, (int)addr, 0, v->iov_base, n, NULL, 0);
		if (k < 0) return k;
		v->iov_len = (size_t)k;
		return 0;
	}
	}
	return -5;  // SINGLESTEP, PEEKUSR and everything else: as a kernel without it
}
