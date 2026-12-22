// Identity, time, random, limits, and the signal/process calls that are stubs until M2's later steps.
#include "lxk.h"
#include <sys/resource.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static clockid_t clock_of(long id) {
	switch (id) {
	case 0: case 5: case 8: return CLOCK_REALTIME;      // REALTIME, REALTIME_COARSE, REALTIME_ALARM
	case 1: case 6: case 7: case 9: return CLOCK_MONOTONIC;  // MONOTONIC, _COARSE, BOOTTIME, BOOTTIME_ALARM
	case 4: return CLOCK_MONOTONIC_RAW;
	case 2: return CLOCK_PROCESS_CPUTIME_ID;
	case 3: return CLOCK_THREAD_CPUTIME_ID;
	default: return (clockid_t)-1;
	}
}

static void ts_put(uint64_t *ts, uint64_t ns) { ts[0] = ns / 1000000000u; ts[1] = ns % 1000000000u; }

// ---- relative timeouts ----
static int ts_valid(const struct timespec *t) { return t->tv_sec >= 0 && t->tv_nsec >= 0 && t->tv_nsec < 1000000000; }
static struct timespec mono_after(struct timespec rel) {  // CLOCK_MONOTONIC now + rel
	struct timespec n;
	clock_gettime(CLOCK_MONOTONIC, &n);
	if (rel.tv_sec > 1000000000000) rel.tv_sec = 1000000000000;  // "forever" must not overflow
	n.tv_sec += rel.tv_sec;
	n.tv_nsec += rel.tv_nsec;
	if (n.tv_nsec >= 1000000000) { n.tv_sec++; n.tv_nsec -= 1000000000; }
	return n;
}
static struct timespec mono_left(struct timespec dl) {
	struct timespec n;
	clock_gettime(CLOCK_MONOTONIC, &n);
	dl.tv_sec -= n.tv_sec;
	dl.tv_nsec -= n.tv_nsec;
	if (dl.tv_nsec < 0) { dl.tv_sec--; dl.tv_nsec += 1000000000; }
	return dl.tv_sec < 0 ? (struct timespec){0, 0} : dl;
}
// ppoll, pselect6: Linux writes the time left into the guest's timespec however the call ends (not for a zero
// timeout, and not where it cannot), so a restart after a stop waits that much longer. dl: NULL if nothing to write.
static void put_left(uint64_t g, const struct timespec *dl, int expired) {
	if (!dl) return;
	int pr = lx_vm_prot(g);
	if (pr > 0 && pr & 2) *(struct timespec *)g = expired ? (struct timespec){0, 0} : mono_left(*dl);
}

// ---- CPU time of this guest process: host rusage minus what it was when the guest started (a host process is
// reused for later guests), plus the totals of children reaped by wait (Linux RUSAGE_CHILDREN, tms_cutime).
// In-process execve keeps both, as Linux; a vfork child's exec image starts from 0, as a fresh Linux child would.
static uint64_t cpu_base[2], cpu_kids[2];  // ns: user, system
static uint64_t tv_ns(struct timeval t) { return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_usec * 1000u; }
static void cpu_host(uint64_t *us, struct rusage *ru) {
	getrusage(RUSAGE_SELF, ru);
	us[0] = tv_ns(ru->ru_utime);
	us[1] = tv_ns(ru->ru_stime);
}
void lx_cpu_start(void) {
	struct rusage ru;
	cpu_host(cpu_base, &ru);
	cpu_kids[0] = cpu_kids[1] = 0;
}
void lx_cpu_self(uint64_t *us) {
	struct rusage ru;
	cpu_host(us, &ru);
	us[0] = us[0] > cpu_base[0] ? us[0] - cpu_base[0] : 0;
	us[1] = us[1] > cpu_base[1] ? us[1] - cpu_base[1] : 0;
}
void lx_cpu_total(uint64_t *us) {  // self + reaped children: what this process reports to its parent at exit
	lx_cpu_self(us);
	us[0] += __atomic_load_n(&cpu_kids[0], __ATOMIC_RELAXED);
	us[1] += __atomic_load_n(&cpu_kids[1], __ATOMIC_RELAXED);
}
void lx_cpu_reaped(const uint64_t *us) {
	__atomic_add_fetch(&cpu_kids[0], us[0], __ATOMIC_RELAXED);
	__atomic_add_fetch(&cpu_kids[1], us[1], __ATOMIC_RELAXED);
}
// Linux struct rusage: two timevals of 8-byte fields, then 14 longs (maxrss in KiB)
void lx_rusage_put(uint64_t *o, const uint64_t *us, const void *host_rusage) {
	const struct rusage *ru = host_rusage;
	if (!o) return;
	memset(o, 0, 144);
	o[0] = us[0] / 1000000000u; o[1] = us[0] % 1000000000u / 1000;
	o[2] = us[1] / 1000000000u; o[3] = us[1] % 1000000000u / 1000;
	if (!ru) return;
	o[4] = (uint64_t)ru->ru_maxrss / 1024;  // Darwin: bytes
	o[8] = (uint64_t)ru->ru_minflt; o[9] = (uint64_t)ru->ru_majflt;
	o[11] = (uint64_t)ru->ru_inblock; o[12] = (uint64_t)ru->ru_oublock;
	o[17] = (uint64_t)ru->ru_nvcsw; o[18] = (uint64_t)ru->ru_nivcsw;
}

long lx_clock_gettime(long id, void *ts) {
	clockid_t c = clock_of(id);
	if (c == (clockid_t)-1) return -22;
	if (id == 2) {  // CLOCK_PROCESS_CPUTIME_ID: this guest only, as times() and getrusage
		uint64_t us[2];
		lx_cpu_self(us);
		ts_put((uint64_t *)ts, us[0] + us[1]);
		return 0;
	}
	return clock_gettime(c, (struct timespec *)ts) ? lx_err(errno) : 0;
}

// __kernel_clock_gettime of the guest vDSO (load.c): called straight from guest code (AAPCS64, guest stack, guest
// x18 is virtual so the real one is free; a signal here is delivered as in guest code). Same clocks as syscall 113.
int lx_vdso_clock_gettime(long id, void *ts) { return (int)lx_clock_gettime(id, ts); }

// ---- Timers: ITIMER_REAL (alarm, setitimer) and POSIX timers (timer_create). One host thread sleeps until the
// earliest deadline, raises the signals that are due and rearms periodic timers by their interval.
// Linux semantics kept: fork does not inherit timers (a child host process starts disarmed); execve keeps
// ITIMER_REAL with its remaining time (in-process exec: the state below just stays) and deletes POSIX timers.
// shortcut: CLOCK_REALTIME timers run on the monotonic clock from the moment they are set (a wall-clock jump does
// not move them); CPU-time clocks are refused. Upgrade if a guest needs either.
// shortcut: ITIMER_VIRTUAL/PROF never fire (sys_misc); no CPU-time accounting to drive them.
// shortcut: a vfork child shares this state with its parent until it execs (its exec image starts disarmed, as a
// Linux vfork child that set no timer); alarm() between vfork and exec (not allowed by POSIX) arms the parent's timer.
#define NTIMERS 33  // [0] ITIMER_REAL; [1 + id] the POSIX timer `id`
struct ptimer { uint64_t due, every, val; int used, sig, notify, tid, overrun, rt; };  // due: CLOCK_MONOTONIC ns, 0 = off
static struct ptimer tm[NTIMERS];
static pthread_mutex_t itl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t itc = PTHREAD_COND_INITIALIZER;
static int it_thread;

static uint64_t now_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void *itimer_main(void *arg) {
	(void)arg;
	pthread_mutex_lock(&itl);
	for (;;) {
		uint64_t n = now_ns(), next = 0;
		int fire = -1;
		for (int i = 0; i < NTIMERS && fire < 0; i++) {
			if (!tm[i].due) continue;
			if (tm[i].due <= n) fire = i;
			else if (!next || tm[i].due < next) next = tm[i].due;
		}
		if (fire < 0) {
			if (!next) { pthread_cond_wait(&itc, &itl); continue; }
			uint64_t d = next - n;
			struct timespec rel = {(time_t)(d / 1000000000u), (long)(d % 1000000000u)};
			pthread_cond_timedwait_relative_np(&itc, &itl, &rel);
			continue;
		}
		struct ptimer *p = &tm[fire];
		uint64_t miss = p->every ? (n - p->due) / p->every : 0;  // periods that went by unsignalled
		p->overrun = miss > 0x7fffffff ? 0x7fffffff : (int)miss;
		p->due = p->every ? p->due + (miss + 1) * p->every : 0;
		struct ptimer f = *p;
		pthread_mutex_unlock(&itl);
		if (!fire) lx_signal_process(14);  // SIGALRM
		else if (f.notify != 1) {          // not SIGEV_NONE: SI_TIMER with si_timerid, si_overrun, si_value
			lx_signal_info(f.sig, -2, (uint64_t)(uint32_t)(fire - 1) | (uint64_t)(uint32_t)f.overrun << 32, f.val);
			struct lx_thread *t = f.notify == 4 ? lx_find_thread(f.tid) : NULL;  // SIGEV_THREAD_ID
			if (t) lx_signal_thread(t, f.sig);
			else lx_signal_process(f.sig);
		}
		pthread_mutex_lock(&itl);
	}
	return NULL;
}

// Arms (v ns from now, then every `every` ns) or disarms (v == 0) timer i. Caller holds itl.
static void arm(int i, uint64_t v, uint64_t every) {
	tm[i].every = v ? every : 0;
	tm[i].due = v ? now_ns() + v : 0;
	if (v && !it_thread) {
		pthread_t th;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		it_thread = !pthread_create(&th, &at, itimer_main, NULL);
		pthread_attr_destroy(&at);
	}
	pthread_cond_signal(&itc);
}
static uint64_t left(int i, uint64_t n) { return tm[i].due > n ? tm[i].due - n : tm[i].due ? 1000 : 0; }

static void tv_put(uint64_t *tv, uint64_t ns) { tv[0] = ns / 1000000000u; tv[1] = ns % 1000000000u / 1000; }
static uint64_t tv_get(const uint64_t *tv) { return tv[0] * 1000000000u + tv[1] * 1000; }

// struct itimerval: {interval, value}, each a timeval {sec, usec} of 8-byte fields
static long itimer_real(const uint64_t *nv, uint64_t *old) {
	if (nv && (nv[1] >= 1000000 || nv[3] >= 1000000)) return -22;
	pthread_mutex_lock(&itl);
	if (old) { tv_put(old, tm[0].every); tv_put(old + 2, left(0, now_ns())); }
	if (nv) arm(0, tv_get(nv + 2), tv_get(nv));
	pthread_mutex_unlock(&itl);
	return 0;
}

// timer_create(clock, sigevent, id*) .. timer_delete. struct sigevent: sigev_value @0, signo @8, notify @12, tid @16.
// struct itimerspec: {interval, value}, each a timespec {sec, nsec}.
static long posix_timer(long nr, const uint64_t *a) {
	if (nr == 107) {
		long c = (long)(int)a[0];
		if (c != 0 && c != 1 && c != 7 && c != 8 && c != 9) return -22;  // REALTIME, MONOTONIC, BOOTTIME(_ALARM)
		const uint8_t *ev = (const uint8_t *)a[1];
		struct ptimer p = {.used = 1, .sig = 14, .rt = c == 0 || c == 8};
		if (ev) {
			memcpy(&p.val, ev, 8);
			memcpy(&p.sig, ev + 8, 4);
			memcpy(&p.notify, ev + 12, 4);
			memcpy(&p.tid, ev + 16, 4);
			if (p.notify != 0 && p.notify != 1 && p.notify != 4) return -22;  // SIGEV_SIGNAL, NONE, THREAD_ID
			if (p.notify != 1 && (p.sig < 1 || p.sig > 64)) return -22;
			if (p.notify == 4 && !lx_find_thread(p.tid)) return -22;
		}
		pthread_mutex_lock(&itl);
		int i = 1;
		while (i < NTIMERS && tm[i].used) i++;
		if (i < NTIMERS) { if (!ev) p.val = (uint64_t)(i - 1); tm[i] = p; }
		pthread_mutex_unlock(&itl);
		if (i == NTIMERS) return -11;  // EAGAIN. shortcut: 32 timers per process, raise NTIMERS if a guest needs more
		*(int32_t *)a[2] = i - 1;
		return 0;
	}
	int i = (int)a[0] + 1;
	if (i < 1 || i >= NTIMERS) return -22;
	long r = 0;
	pthread_mutex_lock(&itl);
	if (!tm[i].used) r = -22;
	else if (nr == 108) { uint64_t *o = (uint64_t *)a[1]; ts_put(o, tm[i].every); ts_put(o + 2, left(i, now_ns())); }
	else if (nr == 109) r = tm[i].overrun;
	else if (nr == 111) { tm[i] = (struct ptimer){0}; pthread_cond_signal(&itc); }
	else {  // 110: timer_settime(id, flags, new, old)
		const uint64_t *nv = (const uint64_t *)a[2];
		uint64_t *o = (uint64_t *)a[3];
		if (nv[1] >= 1000000000u || nv[3] >= 1000000000u) r = -22;
		else {
			if (o) { ts_put(o, tm[i].every); ts_put(o + 2, left(i, now_ns())); }
			uint64_t v = nv[2] * 1000000000u + nv[3];
			if (v && (a[1] & 1)) {  // TIMER_ABSTIME: on the timer's own clock; already past = fire now
				struct timespec c;
				clock_gettime(tm[i].rt ? CLOCK_REALTIME : CLOCK_MONOTONIC, &c);
				uint64_t cn = (uint64_t)c.tv_sec * 1000000000u + (uint64_t)c.tv_nsec;
				v = v > cn ? v - cn : 1;
			}
			arm(i, v, nv[0] * 1000000000u + nv[1]);
		}
	}
	pthread_mutex_unlock(&itl);
	return r;
}

void lx_timers_exec(void) {  // execve: POSIX timers go, ITIMER_REAL stays
	pthread_mutex_lock(&itl);
	for (int i = 1; i < NTIMERS; i++) tm[i] = (struct ptimer){0};
	pthread_cond_signal(&itc);
	pthread_mutex_unlock(&itl);
}

void lx_itimer_reset(void) {  // a reused host process: the next guest starts disarmed
	pthread_mutex_lock(&itl);
	memset(tm, 0, sizeof tm);
	pthread_cond_signal(&itc);
	pthread_mutex_unlock(&itl);
}

// Nice value: the host takes what it can (an app may only raise it); nice_ is what the guest set. Linux keeps it
// across fork and exec; pre-started host processes don't inherit the host value, so fork carries it (process.c).
static int nice_, nice_set;
int lx_nice_get(void) { return nice_set ? nice_ : getpriority(PRIO_PROCESS, 0); }
void lx_nice_set(int v) {
	v = v < -20 ? -20 : v > 19 ? 19 : v;
	setpriority(PRIO_PROCESS, 0, v);
	nice_ = v;
	nice_set = 1;
}


struct lx_cred lx_cred;  // all 0: root

// set*id (mode 0: setuid, 1: setreuid, 2: setresuid) on c = lx_cred.u or .g. -1 leaves an id as it is.
static long set_id_(uint32_t *c, int mode, uint64_t a0, uint64_t a1, uint64_t a2);
static long set_id(uint32_t *c, int mode, uint64_t a0, uint64_t a1, uint64_t a2) {
	struct lx_cred was = lx_cred;
	long r = set_id_(c, mode, a0, a1, a2);
	if (memcmp(was.u, lx_cred.u, sizeof was.u) || memcmp(was.g, lx_cred.g, sizeof was.g)) lk_setcred();
	return r;
}
static long set_id_(uint32_t *c, int mode, uint64_t a0, uint64_t a1, uint64_t a2) {
	uint32_t r = (uint32_t)a0, e = (uint32_t)a1, sv = (uint32_t)a2, none = 0xffffffffu;
	int priv = lx_cred.u[1] == 0;
#define HELD(x) ((x) == c[0] || (x) == c[1] || (x) == c[2])
	if (mode == 0) {
		if (priv) { c[0] = c[1] = c[2] = c[3] = r; return 0; }
		if (r != c[0] && r != c[2]) return -1;
		c[1] = c[3] = r;
		return 0;
	}
	if (mode == 1) {
		if (!priv && ((r != none && r != c[0] && r != c[1]) || (e != none && !HELD(e)))) return -1;
		uint32_t old_r = c[0];
		if (r != none) c[0] = r;
		if (e != none) c[1] = e;
		if (r != none || (e != none && e != old_r)) c[2] = c[1];
		c[3] = c[1];
		return 0;
	}
	if (!priv && ((r != none && !HELD(r)) || (e != none && !HELD(e)) || (sv != none && !HELD(sv)))) return -1;
#undef HELD
	if (r != none) c[0] = r;
	if (e != none) c[1] = e;
	if (sv != none) c[2] = sv;
	c[3] = c[1];
	return 0;
}

// execve: a set-user/group-ID image runs with its owner as the effective id; the saved ids follow the effective ones
void lx_cred_exec(const char *hp) {
	uint32_t uid, gid, setid;
	lx_fs_owner(hp, &uid, &gid, &setid);
	struct lx_cred was = lx_cred;
	if (setid & 04000) lx_cred.u[1] = lx_cred.u[3] = uid;
	if (setid & 02000) lx_cred.g[1] = lx_cred.g[3] = gid;
	lx_cred.u[2] = lx_cred.u[1];
	lx_cred.g[2] = lx_cred.g[1];
	if (memcmp(was.u, lx_cred.u, sizeof was.u) || memcmp(was.g, lx_cred.g, sizeof was.g)) lk_setcred();
}

long sys_misc(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	uint64_t *a = r->x;
	switch (nr) {
	case 90: {  // capget(hdr, data): no capabilities (there is nothing they would grant here)
		uint32_t *hd = (uint32_t *)r->x[0], *d = (uint32_t *)r->x[1];
		if (!hd) return -14;
		if (hd[0] != 0x20080522 && hd[0] != 0x20071026 && hd[0] != 0x19980330) { hd[0] = 0x20080522; return d ? -22 : 0; }
		if (d) memset(d, 0, hd[0] == 0x19980330 ? 12 : 24);  // v1: one {eff, perm, inh}; v2/v3: two
		return 0;
	}
	case 91: {  // capset(hdr, data): giving up is always allowed (setpriv applies its empty sets), none can be gained
		const uint32_t *hd = (uint32_t *)r->x[0], *d = (uint32_t *)r->x[1];
		if (!hd || !d) return -14;
		if (hd[0] != 0x20080522 && hd[0] != 0x20071026 && hd[0] != 0x19980330) return -22;
		for (int i = 0; i < (hd[0] == 0x19980330 ? 3 : 6); i++) if (d[i]) return -1;
		return 0;
	}
	// no namespaces: EPERM is what an unprivileged Linux process gets, and sandboxers (bubblewrap via glycin)
	// recognise it and fall back to running unsandboxed
	case 97: return -1;   // unshare
	case 268: return -1;  // setns
	case 167:                  // prctl: process name; a full capability bounding set
		if (a[0] == 15) {  // PR_SET_NAME: the calling thread's (shortcut: a vfork child's own name is not kept)
			char name[16] = {0};
			snprintf(name, sizeof name, "%.15s", (const char *)a[1]);
			if (!lx_self()->vfork) lx_thread_set_comm(lx_self()->tid, name);
			return 0;
		}
		if (a[0] == 4 || a[0] == 38) return 0;  // DUMPABLE, NO_NEW_PRIVS
		// KEEPCAPS: daemons that drop root ask for it (libcap-ng fails the drop otherwise); there are no capabilities
		if (a[0] == 8) return a[1] > 1 ? -22 : 0;
		if (a[0] == 7) return 0;
		if (a[0] == 1) return a[1] > 64 ? -22 : lk_prctl(1, (int)a[1]);  // PR_SET_PDEATHSIG
		if (a[0] == 36) return lk_prctl(36, a[1] != 0);                  // PR_SET_CHILD_SUBREAPER
		if (a[0] == 2 || a[0] == 37) {  // the gets: into *arg2
			long v = lk_prctl((int)a[0], 0);
			if (v >= 0) *(int32_t *)a[1] = (int32_t)v;
			return v < 0 ? v : 0;
		}
		if (a[0] == 16) {  // PR_GET_NAME
			char name[16] = {0};
			lx_thread_comm(lx_self()->tid, name);
			memcpy((char *)a[1], name, 16);
			return 0;
		}
		if (a[0] == 23) return a[1] <= 40;                      // PR_CAPBSET_READ
		return -22;
	case 172: return lx_getpid();
	case 174: return lx_cred.u[0];  // getuid
	case 175: return lx_cred.u[1];  // geteuid
	case 176: return lx_cred.g[0];  // getgid
	case 177: return lx_cred.g[1];  // getegid
	case 158: {  // getgroups(size, list)
		int size = (int)a[0], n = lx_cred.ngroups;
		if (size < 0 || (size && size < n)) return -22;
		if (size) memcpy((void *)a[1], lx_cred.groups, (size_t)n * sizeof *lx_cred.groups);
		return n;
	}
	case 140: case 141: {  // setpriority / getpriority (kernel ABI returns 20 - nice). The host takes what it can
		// (an app may only raise its nice value); the guest sees the value it set. shortcut: per process, not per pid/pgrp/user
		if ((int)r->x[0] < 0 || (int)r->x[0] > 2) return -22;
		if (nr == 141) return 20 - lx_nice_get();
		if ((int)r->x[0] == 0 && (r->x[1] == 0 || (int)r->x[1] == lx_getpid())) lx_nice_set((int)r->x[2]);
		return 0;
	}
	// set*id with Linux's rules (euid 0 stands for CAP_SETUID/CAP_SETGID). Only the ids the guest sees change:
	// file access stays the app's (shortcut: a dropped process can still open what root could).
	case 146: return set_id(lx_cred.u, 0, r->x[0], -1, -1);       // setuid
	case 144: return set_id(lx_cred.g, 0, r->x[0], -1, -1);       // setgid
	case 145: return set_id(lx_cred.u, 1, r->x[0], r->x[1], -1);  // setreuid
	case 143: return set_id(lx_cred.g, 1, r->x[0], r->x[1], -1);  // setregid
	case 147: return set_id(lx_cred.u, 2, r->x[0], r->x[1], r->x[2]);  // setresuid
	case 149: return set_id(lx_cred.g, 2, r->x[0], r->x[1], r->x[2]);  // setresgid
	case 151: case 152: {  // setfsuid, setfsgid: return the old value
		uint32_t *c = nr == 151 ? lx_cred.u : lx_cred.g, old = c[3], v = (uint32_t)r->x[0];
		if (v != 0xffffffffu && (!lx_cred.u[1] || v == c[0] || v == c[1] || v == c[2] || v == c[3])) c[3] = v;
		if (c[3] != old) lk_setcred();
		return old;
	}
	case 159: {  // setgroups(n, list): root only; kept sorted, as Linux
		if (lx_cred.u[1]) return -1;
		int n = (int)a[0];
		if (n < 0 || n > LX_NGROUPS) return -22;
		const uint32_t *in = (const uint32_t *)a[1];
		for (int i = 0, j; i < n; i++) {
			uint32_t g = in[i];
			for (j = i; j && lx_cred.groups[j - 1] > g; j--) lx_cred.groups[j] = lx_cred.groups[j - 1];
			lx_cred.groups[j] = g;
		}
		lx_cred.ngroups = n;
		lk_setgroups(lx_cred.groups, n);
		return 0;
	}
	case 148: case 150: {  // getresuid, getresgid
		const uint32_t *c = nr == 148 ? lx_cred.u : lx_cred.g;
		for (int i = 0; i < 3; i++) if (r->x[i]) *(uint32_t *)r->x[i] = c[i];
		return 0;
	}
	case 154: return lk_setpgid((int)r->x[0], (int)r->x[1]);
	case 155: return lk_getpgid((int)r->x[0]);
	case 156: return lk_getsid((int)r->x[0]);
	case 157: return lk_setsid();
	case 160: {  // uname: struct new_utsname, 6 x 65 bytes
		char names[2][65];
		lk_uts(names);
		const char *f[6] = {"Linux", names[0], "6.6.0-fairyland", "#1 SMP", "aarch64", names[1]};
		char *u = (char *)a[0];
		memset(u, 0, 6 * 65);
		for (int i = 0; i < 6; i++) strncpy(u + 65 * i, f[i], 64);
		return 0;
	}
	case 161: case 162:  // sethostname, setdomainname(name, len): root
		if (lx_cred.u[1]) return -1;
		if ((int)a[1] < 0 || (int)a[1] > 64) return -22;
		lk_uts_set(nr == 162, (const char *)a[0], (size_t)(int)a[1]);
		return 0;
	case 113: return lx_clock_gettime((long)a[0], (void *)a[1]);
	case 114: {  // clock_getres
		clockid_t c = clock_of((long)a[0]);
		if (c == (clockid_t)-1) return -22;
		return a[1] && clock_getres(c, (struct timespec *)a[1]) ? lx_err(errno) : 0;
	}
	case 153: {  // times(struct tms *): clock ticks at 100 Hz (musl/glibc _SC_CLK_TCK)
		if (a[0]) {
			uint64_t us[2], *o = (uint64_t *)a[0];
			lx_cpu_self(us);
			o[0] = us[0] / 10000000u; o[1] = us[1] / 10000000u;
			o[2] = cpu_kids[0] / 10000000u; o[3] = cpu_kids[1] / 10000000u;
		}
		return (long)(now_ns() / 10000000u);
	}
	case 165: {  // getrusage(who, struct rusage *): SELF 0, CHILDREN -1, THREAD 1
		uint64_t us[2];
		struct rusage ru;
		long who = (long)(int)a[0];
		if (who == 0) {
			lx_cpu_self(us);
			getrusage(RUSAGE_SELF, &ru);
			lx_rusage_put((uint64_t *)a[1], us, &ru);
		} else if (who == -1) {
			lx_rusage_put((uint64_t *)a[1], cpu_kids, NULL);
		} else if (who == 1) {  // shortcut: the thread's CPU time is all reported as user time
			struct timespec t;
			clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
			us[0] = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; us[1] = 0;
			lx_rusage_put((uint64_t *)a[1], us, NULL);
		} else return -22;
		return 0;
	}
	case 169: return gettimeofday((struct timeval *)a[0], NULL) ? lx_err(errno) : 0;
	case 101: case 115: {  // nanosleep(req, rem), clock_nanosleep(clock, flags, req, rem)
		int absolute = nr == 115 && (a[1] & 1);
		struct timespec t = *(const struct timespec *)a[nr == 101 ? 0 : 2];
		if (!absolute && ts_valid(&t)) {  // made again after a stop: until the same deadline, whatever req holds now
			struct lx_thread *th = lx_self();
			if (th->restarted == nr) t = mono_left(th->deadline);
			else th->deadline = mono_after(t);
		}
		if (absolute) {  // TIMER_ABSTIME
			struct timespec now;
			clock_gettime(clock_of((long)a[0]), &now);
			t.tv_sec -= now.tv_sec; t.tv_nsec -= now.tv_nsec;
			if (t.tv_nsec < 0) { t.tv_nsec += 1000000000; t.tv_sec--; }
			if (t.tv_sec < 0) return 0;
		}
		struct timespec *rem = absolute ? NULL : (struct timespec *)a[nr == 101 ? 1 : 3];  // relative only
		return nanosleep(&t, rem) ? lx_err(errno) : 0;
	}
	case 124: sched_yield(); return 0;
	case 278: arc4random_buf((void *)a[0], a[1]); return (long)a[1];  // getrandom
	case 261: {  // prlimit64(pid, res, new, old)
		if (a[3]) {
			uint64_t *o = (uint64_t *)a[3];
			o[0] = o[1] = ~0ull;
			if (a[1] == 3) o[0] = o[1] = 8 << 20;  // RLIMIT_STACK
			if (a[1] == 7) o[0] = o[1] = 1024;     // RLIMIT_NOFILE
		}
		return 0;
	}
	case 123: {  // sched_getaffinity: report one CPU per core
		long n = sysconf(_SC_NPROCESSORS_ONLN), sz = (long)a[1] < 8 ? (long)a[1] : 8;
		uint64_t m = n >= 64 ? ~0ull : (1ull << n) - 1;
		memset((void *)a[2], 0, a[1]);
		memcpy((void *)a[2], &m, (size_t)sz);
		return sz;
	}
	case 179: {  // sysinfo
		memset((void *)a[0], 0, 112);
		uint64_t *s = (uint64_t *)a[0];
		s[0] = now_ns() / 1000000000u;  // uptime, the /proc/uptime clock (busybox ps ELAPSED = uptime - starttime)
		lx_meminfo(&s[4], &s[5]);  // totalram, freeram
		((uint32_t *)a[0])[26] = 1;            // mem_unit
		return 0;
	}
	case 72: {  // pselect6(n, rd, wr, ex, timeout, sigmask): as ppoll over the set bits (guest fds -> host fds)
		// a[5]: {const sigset_t *, size_t} (lx_sigmask_begin)
		int n = (int)a[0];
		uint64_t *set[3] = {(uint64_t *)a[1], (uint64_t *)a[2], (uint64_t *)a[3]};
		if (n < 0 || n > 1024) return -22;
		static const short ev[3] = {POLLIN, POLLOUT, POLLPRI};
		struct pollfd hp[1024];
		int gfd[1024], k = 0;
		for (int fd = 0; fd < n; fd++) {
			short e = 0;
			for (int i = 0; i < 3; i++) if (set[i] && (set[i][fd / 64] >> (fd % 64) & 1)) e |= ev[i];
			if (!e) continue;
			if (k == 1024) return -22;
			int h = lx_fd_host(fd);
			if (h < 0) return -9;
			hp[k] = (struct pollfd){.fd = h, .events = e};
			gfd[k++] = fd;
		}
		const struct timespec *t = (const struct timespec *)a[4];
		if (t && !ts_valid(t)) return -22;
		int ms = t ? t->tv_sec > 2000000 ? 2000000000 : (int)(t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000) : -1;
		struct timespec dls, *dl = NULL;
		if (ms > 0) dls = mono_after(*t), dl = &dls;
		const uint64_t *sm = a[5] ? *(const uint64_t **)a[5] : NULL;
		long rc = lx_sigmask_begin(sm, a[5] ? ((const uint64_t *)a[5])[1] : 8);
		int v = rc ? -1 : poll(hp, (nfds_t)k, ms);
		long err = rc ? rc : v < 0 ? lx_err(errno) : 0;
		put_left(a[4], dl, !err && !v);
		if (err) return lx_sigmask_end(sm, err);
		lx_sigmask_end(sm, v);
		for (int i = 0; i < 3; i++) if (set[i]) memset(set[i], 0, (size_t)(n + 63) / 64 * 8);
		int count = 0;
		for (int j = 0; j < k; j++) {
			short r = hp[j].revents;
			int fd = gfd[j];
			// select reports errors and hangups as readable/writable so the next call sees them
			if ((hp[j].events & POLLIN) && (r & (POLLIN | POLLHUP | POLLERR))) { set[0][fd / 64] |= 1ull << (fd % 64); count++; }
			if ((hp[j].events & POLLOUT) && (r & (POLLOUT | POLLERR | POLLHUP))) { set[1][fd / 64] |= 1ull << (fd % 64); count++; }
			if ((hp[j].events & POLLPRI) && (r & POLLPRI)) { set[2][fd / 64] |= 1ull << (fd % 64); count++; }
		}
		return count;
	}
	case 103: case 102: {  // setitimer(which, new, old), getitimer(which, cur)
		uint64_t *out = (uint64_t *)a[nr == 103 ? 2 : 1];
		if (a[0] != 0) {  // shortcut: ITIMER_VIRTUAL/PROF never fire; they read as disarmed
			if (out) memset(out, 0, 32);
			return a[0] <= 2 ? 0 : -22;
		}
		return itimer_real(nr == 103 ? (const uint64_t *)a[1] : NULL, out);
	}
	case 107: case 108: case 109: case 110: case 111: return posix_timer(nr, a);
	case 73: {  // ppoll(fds, n, timeout, sigmask): pollfd layout and POLL* bits match Darwin
		const struct timespec *t = (const struct timespec *)a[2];
		if (t && !ts_valid(t)) return -22;
		int ms = t ? t->tv_sec > 2000000 ? 2000000000 : (int)(t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000) : -1;  // rounded up: 0.5 ms must not poll once
		struct timespec dls, *dl = NULL;
		if (ms > 0) dls = mono_after(*t), dl = &dls;
		struct pollfd *g = (struct pollfd *)a[0], hp[1024];  // RLIMIT_NOFILE as reported
		nfds_t n = (nfds_t)a[1];
		if (n > 1024) return -22;
		for (nfds_t i = 0; i < n; i++) hp[i] = (struct pollfd){.fd = g[i].fd < 0 ? -1 : lx_fd_host(g[i].fd), .events = g[i].events};
		if (lx_strace) {
			char d[512]; size_t o = 0;
			for (nfds_t i = 0; i < n && o < sizeof d - 40; i++)
				o += (size_t)snprintf(d + o, sizeof d - o, " %d->%d/%#x/ty%d", g[i].fd, hp[i].fd, g[i].events, g[i].fd >= 0 ? lx_fd_tty(g[i].fd) : 0);
			LOG("[lxk %d] ppoll fds:%s ms %d", lx_getpid(), d, ms);
		}
		const uint64_t *sm = (const uint64_t *)a[3];
		long rc = lx_sigmask_begin(sm, a[4]);
		if (rc) {
			put_left(a[2], dl, 0);
			return lx_sigmask_end(sm, rc);
		}
		int v;
		if (lx_strace && ms < 0) {  // debugging hangs: wake every 2 s and log what each fd holds
			while ((v = poll(hp, n, 2000)) == 0) {
				char d[512]; size_t o = 0;
				for (nfds_t i = 0; i < n && o < sizeof d - 40; i++) {
					int q = -1, ty = 0; socklen_t tl = sizeof ty;
					ioctl(hp[i].fd, FIONREAD, &q);
					getsockopt(hp[i].fd, SOL_SOCKET, SO_TYPE, &ty, &tl);
					o += (size_t)snprintf(d + o, sizeof d - o, " %d:nread=%d,sotype=%d", hp[i].fd, q, ty);
				}
				LOG("[lxk %d] ppoll still waiting:%s", lx_getpid(), d);
			}
		} else {
			v = poll(hp, n, ms);
		}
		long err = v < 0 ? lx_err(errno) : 0;
		put_left(a[2], dl, !v);
		if (err) return lx_sigmask_end(sm, err);
		lx_sigmask_end(sm, v);
		for (nfds_t i = 0; i < n; i++) g[i].revents = g[i].fd >= 0 && hp[i].fd < 0 ? POLLNVAL : hp[i].revents;
		return v;
	}
	case 435: return -38;  // clone3: musl falls back to clone
	case 283: case 293: return -38;  // membarrier, rseq
	}
	*handled = 0;
	return 0;
}
