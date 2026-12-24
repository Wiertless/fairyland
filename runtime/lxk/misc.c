// Identity, time, random, limits, and the signal/process calls that are stubs until M2's later steps.
#include "lxk.h"
#include <sys/resource.h>
#include <errno.h>
#include <stdatomic.h>
#include <sys/event.h>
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
#include <mach/mach.h>

static clockid_t clock_of(long id) {
	switch (id) {
	case 0: case 5: case 8: return CLOCK_REALTIME;      // REALTIME, REALTIME_COARSE, REALTIME_ALARM
	case 1: case 6: case 7: case 9: return CLOCK_MONOTONIC;  // MONOTONIC, _COARSE, BOOTTIME, BOOTTIME_ALARM
	case 4: return CLOCK_MONOTONIC_RAW;
	default: return (clockid_t)-1;
	}
}

static uint64_t sec_ns(uint64_t s) { return (s < 4000000000u ? s : 4000000000u) * 1000000000u; }  // "never" must not wrap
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

// nanosleep, but on time: Darwin ends sleeps and condition waits tens of ms late to batch them (animations stutter), a
// wait on a kqueue only a fraction of one. Nothing is ever watched by this one
int lx_nap(const struct timespec *t, struct timespec *rem) {
	static _Atomic int kq = -1;
	int q = atomic_load(&kq), none = -1;
	if (t->tv_sec >= 100 || t->tv_nsec < 0 || t->tv_nsec >= 1000000000 || t->tv_sec < 0) return nanosleep(t, rem);
	if (q < 0 && (q = kqueue()) >= 0 && !atomic_compare_exchange_strong(&kq, &none, q)) close(q), q = none;
	if (q < 0) return nanosleep(t, rem);
	uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), want = (uint64_t)t->tv_sec * 1000000000u + (uint64_t)t->tv_nsec;
	struct kevent none_;
	int r = kevent(q, NULL, 0, &none_, 1, t);
	if (r >= 0) return 0;
	uint64_t took = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0, left = took < want ? want - took : 0;
	if (rem) *rem = (struct timespec){(time_t)(left / 1000000000u), (long)(left % 1000000000u)};
	return -1;
}

static int ms_of(struct timespec t) {  // for poll; rounded up: 0.5 ms must not poll once
	return t.tv_sec > 2000000 ? 2000000000 : (int)(t.tv_sec * 1000 + (t.tv_nsec + 999999) / 1000000);
}
// Linux's POLLWRNORM (0x100) and POLLWRBAND (0x200) are other things on Darwin; both mean POLLOUT here
static short ev_in(short e) { return (short)((e & 0x20ff) | (e & 0x300 ? POLLOUT : 0)); }  // 0x2000: POLLRDHUP, lx_poll_fix's
static short ev_out(short asked, short re) {
	if (re & POLLOUT && asked & 0x300) re = (short)((re & (asked & POLLOUT ? ~0 : ~POLLOUT)) | (asked & 0x300));
	return re;
}
// poll() until there is something Linux would report. hp[i] is guest fd gfd[i * step]'s; until: the deadline that ms
// stands for, NULL: none. -> how many have events, or -errno
static long poll_(struct pollfd *hp, nfds_t n, const int *gfd, int step, int ms, const struct timespec *until);
// Darwin tells only the last of several entries for one file (they are one knote). -> is there a file twice?
static int twice(const struct pollfd *hp, nfds_t n) {
	uint64_t seen[4] = {0};
	for (nfds_t i = 0; i < n; i++) {
		if (hp[i].fd < 0) continue;
		uint64_t *w = &seen[hp[i].fd >> 6 & 3], b = 1ull << (hp[i].fd & 63);
		if (*w & b) for (nfds_t j = 0; j < i; j++) if (hp[j].fd == hp[i].fd) return 1;  // (or 256 apart)
		*w |= b;
	}
	return 0;
}
static long poll_twice(struct pollfd *hp, nfds_t n, const int *gfd, int step, int ms, const struct timespec *until) {
	struct pollfd one[1024];
	uint16_t at[1024];
	memcpy(one, hp, n * sizeof *hp);
	for (nfds_t i = 0; i < n; i++) {
		nfds_t j = 0;
		while (j < i && (hp[i].fd < 0 || hp[j].fd != hp[i].fd)) j++;
		at[i] = (uint16_t)j;
		if (j < i) one[j].events |= hp[i].events, one[i].fd = -1;
	}
	long v = poll_(one, n, gfd, step, ms, until), k = 0;
	for (nfds_t i = 0; i < n && v >= 0; i++) {
		hp[i].revents = hp[i].fd < 0 ? 0 : (short)(one[at[i]].revents & (hp[i].events | POLLERR | POLLHUP | POLLNVAL));
		k += !!hp[i].revents;
	}
	return v < 0 ? v : k;
}
static long poll_(struct pollfd *hp, nfds_t n, const int *gfd, int step, int ms, const struct timespec *until) {
	if (n > 1 && twice(hp, n)) return poll_twice(hp, n, gfd, step, ms, until);
	for (int rounds = 0;; rounds++) {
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
				LOG("[lxk %d] poll still waiting:%s", lx_getpid(), d);
			}
		} else {
			v = poll(hp, n, ms);
		}
		if (v <= 0) return v ? lx_err(errno) : 0;
		for (nfds_t i = 0; i < n; i++) {
			if (hp[i].fd < 0 || !hp[i].revents) continue;
			int g = gfd[i * (nfds_t)step], kind = lx_fd_tty(g);
			hp[i].revents = lx_poll_fix(hp[i].fd, kind, hp[i].events, hp[i].revents);
			if (kind == LX_DEV_EPOLL && hp[i].revents & POLLIN && !lx_epoll_ready(g)) hp[i].revents &= ~POLLIN;
			v -= !hp[i].revents;
		}
		if (v || !ms) return v;
		if (until && !(ms = ms_of(mono_left(*until)))) return 0;
		if (lx_signal_deliverable(lx_self())) return -4;
		if (rounds) usleep(1000);
	}
}

// ---- CPU time of this guest process: host rusage minus what it was when the guest started (a host process is
// reused for later guests), plus the totals of children reaped by wait (Linux RUSAGE_CHILDREN, tms_cutime).
// In-process execve keeps both, as Linux; a vfork child's exec image starts from 0, as a fresh Linux child would.
static uint64_t cpu_base[2], cpu_kids[3];  // ns: user, system; KiB: the largest child
static uint64_t tv_ns(struct timeval t) { return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_usec * 1000u; }
static void cpu_host(uint64_t *us, struct rusage *ru) {
	getrusage(RUSAGE_SELF, ru);
	us[0] = tv_ns(ru->ru_utime);
	us[1] = tv_ns(ru->ru_stime);
}
const uint64_t *lx_cpu_start(void) {
	struct rusage ru;
	cpu_host(cpu_base, &ru);
	cpu_kids[0] = cpu_kids[1] = cpu_kids[2] = 0;
	return cpu_base;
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
	struct rusage ru;
	getrusage(RUSAGE_SELF, &ru);  // shortcut: of the host process, which an earlier guest may have made large
	uint64_t kid = __atomic_load_n(&cpu_kids[2], __ATOMIC_RELAXED), own = (uint64_t)ru.ru_maxrss / 1024;  // Darwin: bytes
	us[2] = own > kid ? own : kid;
}
void lx_cpu_reaped(const uint64_t *us) {
	__atomic_add_fetch(&cpu_kids[0], us[0], __ATOMIC_RELAXED);
	__atomic_add_fetch(&cpu_kids[1], us[1], __ATOMIC_RELAXED);
	if (us[2] > __atomic_load_n(&cpu_kids[2], __ATOMIC_RELAXED)) __atomic_store_n(&cpu_kids[2], us[2], __ATOMIC_RELAXED);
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

// ---- CPU clocks: a process's or thread's own, and another's (clock_getcpuclockid, pthread_getcpuclockid) ----
// Linux clock ids: 2, 3 the caller's process and thread; negative: ~pid << 3, | 4 a thread, | 0 PROF 1 VIRT 2 SCHED.
static int thread_cpu(mach_port_t thread, uint64_t us[2]) {
	thread_basic_info_data_t i;
	mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
	if (thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&i, &n)) return -22;
	us[0] = (uint64_t)i.user_time.seconds * 1000000000u + (uint64_t)i.user_time.microseconds * 1000u;
	us[1] = (uint64_t)i.system_time.seconds * 1000000000u + (uint64_t)i.system_time.microseconds * 1000u;
	return 0;
}

static long cpu_clock(long id, uint64_t *ns) {
	uint64_t us[2] = {0, 0};
	int type = 2;
	if (id == 2) lx_cpu_self(us);
	else if (id == 3) {
		struct timespec t;
		if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) return lx_err(errno);
		us[0] = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
	} else {
		int pid = (int)~((int)id >> 3);
		type = (int)id & 3;
		if (type == 3) return -22;
		if (id & 4) {  // a thread of this process
			long p = lx_thread_port(pid ? pid : lx_self()->tid);
			if (p < 0 || (p && thread_cpu((mach_port_t)p, us))) return -22;  // (one whose host thread is starting has used none)
		} else if (!pid || pid == lx_getpid()) lx_cpu_self(us);
		else {
			// [VERIFY] iOS may refuse another extension's numbers (proc_pidinfo): the clock stands still then
			int fd = -1;
			struct lk_pinfo o;
			long n = lk_procinfo(pid, 1, &fd);
			int ok = n > 0 && fd >= 0 && pread(fd, &o, sizeof o, 0) == (ssize_t)sizeof o;
			if (fd >= 0) close(fd);
			if (!ok) return -22;
			us[0] = o.utime_ns, us[1] = o.stime_ns;
		}
	}
	*ns = type == 1 ? us[0] : us[0] + us[1];
	return 0;
}
static int is_cpu_clock(long id) { return id == 2 || id == 3 || id < 0; }

long lx_clock_gettime(long id, void *ts) {
	id = (int)id;
	if (is_cpu_clock(id)) {
		uint64_t ns;
		long e = cpu_clock(id, &ns);
		if (!e) ts_put((uint64_t *)ts, ns);
		return e;
	}
	clockid_t c = clock_of(id);
	if (c == (clockid_t)-1) return -22;
	return clock_gettime(c, (struct timespec *)ts) ? lx_err(errno) : 0;
}

// __kernel_clock_gettime of the guest vDSO (load.c): called straight from guest code (AAPCS64, guest stack, guest
// x18 is virtual so the real one is free; a signal here is delivered as in guest code). Same clocks as syscall 113.
int lx_vdso_clock_gettime(long id, void *ts) { return (int)lx_clock_gettime(id, ts); }

// ---- Timers: ITIMER_REAL, VIRTUAL, PROF (alarm, setitimer), RLIMIT_CPU and POSIX timers (timer_create). One host
// thread sleeps until the earliest may be due, raises the signals and rearms periodic timers by their interval. A
// CPU-time timer is looked at as often as its process could use up what is left.
// Linux semantics kept: fork does not inherit timers (a child host process starts disarmed, but for its RLIMIT_CPU);
// execve keeps the itimers with their remaining time (in-process exec: the state below just stays) and deletes POSIX
// timers. Absolute CLOCK_REALTIME timers follow the wall clock.
// shortcut: a vfork child shares this state with its parent until it execs (its exec image starts disarmed, as a
// Linux vfork child that set no timer); alarm() between vfork and exec (not allowed by POSIX) arms the parent's timer.
// shortcut: timer_create refuses another process's CPU clock. A CPU timer's signal goes to the process, not to the
// thread that used the time.
enum { T_REAL, T_VIRT, T_PROF, T_XCPU, T_POSIX };
#define NTIMERS (T_POSIX + 1024)  // [T_POSIX + id]: the POSIX timer `id`
enum { CLK_MONO = 0, CLK_WALL = 1 };  // else a CPU clock id (2 or negative)
struct ptimer { uint64_t due, every, val; int used, sig, notify, tid, miss, rt; long clk; };  // due: ns on clk, 0 = off
static struct ptimer tm[NTIMERS];
static _Atomic int overrun[NTIMERS];  // of each timer's last delivered signal (timer_getoverrun)
void lx_timer_taken(int id, int n) { if (id >= 0 && id < NTIMERS - T_POSIX) overrun[id + T_POSIX] = n; }
static pthread_mutex_t itl = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t itc = PTHREAD_COND_INITIALIZER;
static int it_thread;
static uint64_t cpu_hard = ~0ull;  // RLIMIT_CPU's hard limit, ns

static uint64_t now_ns(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
static uint64_t timer_now(long clk) {
	if (clk == CLK_MONO) return now_ns();
	if (clk == CLK_WALL) return clock_gettime_nsec_np(CLOCK_REALTIME);
	uint64_t ns = 0;
	cpu_clock(clk, &ns);  // a thread that went: stands still
	return ns;
}

static void *itimer_main(void *arg) {
	(void)arg;
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpu < 1) ncpu = 1;
	pthread_mutex_lock(&itl);
	for (;;) {
		uint64_t wait = ~0ull, n = 0;
		int fire = -1;
		for (int i = 0; i < NTIMERS && fire < 0; i++) {
			if (!tm[i].due) continue;
			n = timer_now(tm[i].clk);
			if (tm[i].due <= n) { fire = i; break; }
			uint64_t d = tm[i].due - n;
			if (tm[i].clk == CLK_WALL && d > 100000000) d = 100000000;  // the clock may be set
			else if (tm[i].clk != CLK_MONO && tm[i].clk != CLK_WALL) {
				d /= (uint64_t)ncpu;
				d = d < 1000000 ? 1000000 : d > 100000000 ? 100000000 : d;
			}
			if (d < wait) wait = d;
		}
		if (fire < 0) {
			if (wait == ~0ull) { pthread_cond_wait(&itc, &itl); continue; }
			struct timespec rel = {(time_t)(wait / 1000000000u), (long)(wait % 1000000000u)};
			pthread_cond_timedwait_relative_np(&itc, &itl, &rel);
			continue;
		}
		struct ptimer *p = &tm[fire];
		uint64_t miss = p->every ? (n - p->due) / p->every : 0;  // periods that went by unsignalled
		p->miss = miss > 0x7fffffff ? 0x7fffffff : (int)miss;
		p->due = p->every ? p->due + (miss + 1) * p->every : 0;
		struct ptimer f = *p;
		pthread_mutex_unlock(&itl);
		if (fire == T_REAL) lx_signal_process(14);       // SIGALRM
		else if (fire == T_VIRT) lx_signal_process(26);  // SIGVTALRM
		else if (fire == T_PROF) lx_signal_process(27);  // SIGPROF
		else if (fire == T_XCPU) lx_signal_process(n >= cpu_hard ? 9 : 24);  // SIGKILL, SIGXCPU
		else if (f.notify != 1) {  // not SIGEV_NONE: SI_TIMER with si_timerid, si_overrun, si_value
			struct lk_sinfo si = {.code = -2, .a = (uint32_t)(fire - T_POSIX) | (uint64_t)(uint32_t)f.miss << 32, .b = f.val};
			struct lx_thread *t = f.notify == 4 ? lx_find_thread(f.tid) : NULL;  // SIGEV_THREAD_ID
			if (t || f.notify != 4) lx_signal_send(t, f.sig, &si);
		}
		pthread_mutex_lock(&itl);
	}
	return NULL;
}

// Arms timer i to be due at `due` on its clock (0: off), then every `every` ns. Caller holds itl.
static void arm(int i, uint64_t due, uint64_t every) {
	tm[i].every = due ? every : 0;
	tm[i].due = due;
	if (due && !it_thread) {
		pthread_t th;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		it_thread = !pthread_create(&th, &at, itimer_main, NULL);
		pthread_attr_destroy(&at);
	}
	pthread_cond_signal(&itc);
}
static uint64_t left(int i) {
	if (!tm[i].due) return 0;
	uint64_t n = timer_now(tm[i].clk);
	return tm[i].due > n ? tm[i].due - n : 1000;
}

// The caller's RLIMIT_CPU changed, or a process starts with one (a vfork child's waits for its exec image)
void lx_cpu_limit(void) {
	if (lx_vview()) return;
	struct lx_rlim l = lx_rlimits()[0];
	pthread_mutex_lock(&itl);
	uint64_t at = l.cur < l.max ? l.cur : l.max;
	cpu_hard = l.max < ~0ull / 1000000000u ? l.max * 1000000000u : ~0ull;
	tm[T_XCPU].clk = 2;
	if (at >= ~0ull / 1000000000u) tm[T_XCPU].due = 0;
	else arm(T_XCPU, at ? at * 1000000000u : 1, 1000000000u);
	pthread_mutex_unlock(&itl);
}

static void tv_put(uint64_t *tv, uint64_t ns) { tv[0] = ns / 1000000000u; tv[1] = ns % 1000000000u / 1000; }
static uint64_t tv_get(const uint64_t *tv) { return sec_ns(tv[0]) + tv[1] * 1000; }

// struct itimerval: {interval, value}, each a timeval {sec, usec} of 8-byte fields
static long itimer(int which, const uint64_t *nv, uint64_t *old) {
	if (which < 0 || which > 2) return -22;
	uint64_t n[4] = {0}, o[4];  // the guest's memory is not touched with the lock held
	if (nv) memcpy(n, nv, sizeof n);
	if (n[1] >= 1000000 || n[3] >= 1000000 || (int64_t)n[0] < 0 || (int64_t)n[2] < 0) return -22;
	pthread_mutex_lock(&itl);
	// VIRT: this process's user time (the clock id of pid 0, type VIRT)
	tm[which].clk = which == T_REAL ? CLK_MONO : which == T_VIRT ? (long)(int)((~0u << 3) | 1) : 2;
	tv_put(o, tm[which].every); tv_put(o + 2, left(which));
	if (nv) arm(which, tv_get(n + 2) ? timer_now(tm[which].clk) + tv_get(n + 2) : 0, tv_get(n));
	pthread_mutex_unlock(&itl);
	if (old) memcpy(old, o, sizeof o);
	return 0;
}

// timer_create(clock, sigevent, id*) .. timer_delete. struct sigevent: sigev_value @0, signo @8, notify @12, tid @16.
// struct itimerspec: {interval, value}, each a timespec {sec, nsec}.
static long posix_timer(long nr, const uint64_t *a) {
	if (nr == 107) {
		long c = (long)(int)a[0];
		if (c != 0 && c != 1 && c != 7 && c != 8 && c != 9 && !is_cpu_clock(c)) return -22;  // REALTIME, MONOTONIC, BOOTTIME(_ALARM)
		if (c == 3) c = (long)(int)((~(uint32_t)lx_self()->tid << 3) | 6);  // this thread's, whoever looks
		uint64_t ns;
		if (c < 0) {
			int pid = (int)~((int)c >> 3);
			if ((!(c & 4) && pid && pid != lx_getpid()) || cpu_clock(c, &ns)) return -22;
		}
		const uint8_t *ev = (const uint8_t *)a[1];
		struct ptimer p = {.used = 1, .sig = 14, .rt = c == 0 || c == 8};
		p.clk = is_cpu_clock(c) ? c : CLK_MONO;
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
		int i = T_POSIX;
		while (i < NTIMERS && tm[i].used) i++;
		if (i < NTIMERS) { if (!ev) p.val = (uint64_t)(i - T_POSIX); tm[i] = p; overrun[i] = 0; }
		pthread_mutex_unlock(&itl);
		if (i == NTIMERS) return -11;  // EAGAIN, as past RLIMIT_SIGPENDING
		int32_t id = i - T_POSIX;
		if (!lx_copy((void *)a[2], &id, sizeof id)) return 0;
		pthread_mutex_lock(&itl);
		tm[i] = (struct ptimer){0};
		pthread_mutex_unlock(&itl);
		return -14;
	}
	if (a[0] >= NTIMERS - T_POSIX) return -22;
	int i = (int)a[0] + T_POSIX;
	long r = 0;
	uint64_t nv[4] = {0}, o[4] = {0}, *out = nr == 108 ? (uint64_t *)a[1] : nr == 110 ? (uint64_t *)a[3] : NULL;
	if (nr == 110) memcpy(nv, (const uint64_t *)a[2], sizeof nv);
	pthread_mutex_lock(&itl);
	if (!tm[i].used) r = -22;
	else if (nr == 108) { ts_put(o, tm[i].every); ts_put(o + 2, left(i)); }
	else if (nr == 109) r = overrun[i];
	else if (nr == 111) { tm[i] = (struct ptimer){0}; pthread_cond_signal(&itc); }
	else {  // 110: timer_settime(id, flags, new, old)
		if (nv[1] >= 1000000000u || nv[3] >= 1000000000u || (int64_t)nv[0] < 0 || (int64_t)nv[2] < 0) r = -22;
		else {
			ts_put(o, tm[i].every); ts_put(o + 2, left(i));
			uint64_t v = sec_ns(nv[2]) + nv[3];
			if (tm[i].clk == CLK_MONO || tm[i].clk == CLK_WALL) tm[i].clk = tm[i].rt && (a[1] & 1) ? CLK_WALL : CLK_MONO;
			if (v && !(a[1] & 1)) v += timer_now(tm[i].clk);  // TIMER_ABSTIME is on the timer's own clock already
			arm(i, v, sec_ns(nv[0]) + nv[1]);
		}
	}
	pthread_mutex_unlock(&itl);
	if (!r && out) memcpy(out, o, sizeof o);
	return r;
}

void lx_timers_exec(void) {  // execve: POSIX timers go, the itimers stay
	pthread_mutex_lock(&itl);
	for (int i = T_POSIX; i < NTIMERS; i++) tm[i] = (struct ptimer){0};
	pthread_cond_signal(&itc);
	pthread_mutex_unlock(&itl);
}

static int cleared, read_done;  // of the kernel log (syslog_)
void lx_itimer_reset(void) {  // a reused host process: the next guest starts disarmed
	cleared = read_done = 0;
	pthread_mutex_lock(&itl);
	memset(tm, 0, sizeof tm);
	pthread_cond_signal(&itc);
	pthread_mutex_unlock(&itl);
}

// Nice value: the host takes what it can (an app may only raise it); nice_ is what the guest set. Linux keeps it
// across fork and exec; pre-started host processes don't inherit the host value, so fork carries it (process.c).
static int nice_;
int lx_nice_get(void) { return nice_; }
void lx_nice_set(int v) {
	v = v < -20 ? -20 : v > 19 ? 19 : v;
	if (v != nice_) setpriority(PRIO_PROCESS, 0, v);
	nice_ = v;
}


struct lx_cred lx_cred;  // all 0: root

enum { P_NODUMP = 1, P_KEEPCAPS = 2, P_NNP = 4, P_THP = 8, P_MCE = 4 };  // lx_sched.prctl (P_MCE: 2 bits there)
int lx_prctl_nnp(const struct lx_thread *t) { return !!(t->sched.prctl & P_NNP); }

// set*id (mode 0: setuid, 1: setreuid, 2: setresuid) on c = lx_cred.u or .g. -1 leaves an id as it is.
static long set_id_(uint32_t *c, int mode, uint64_t a0, uint64_t a1, uint64_t a2);
// capabilities(7), "Effect of user ID changes on capabilities"
enum { NOROOT = 1, NO_SETUID_FIXUP = 4, KEEP_CAPS = 0x10, NO_AMBIENT = 0x40 };  // securebits
#define CAP_FS 0x10800021full  // what goes with the filesystem uid: CHOWN .. FSETID, LINUX_IMMUTABLE, MKNOD, MAC_OVERRIDE
static void caps_setuid(const uint32_t *o, const uint32_t *n) {  // old and new uids
	uint64_t *cap = lx_cred.cap;
	const struct lx_sched *s = &lx_self()->sched;
	if (s->securebits & NO_SETUID_FIXUP) return;
	if ((!o[0] || !o[1] || !o[2]) && n[0] && n[1] && n[2]) {
		if (!(s->prctl & P_KEEPCAPS) && !(s->securebits & KEEP_CAPS)) cap[0] = cap[1] = 0;
		cap[3] = 0;
	}
	if (!o[1] && n[1]) cap[0] = 0;
	if (o[1] && !n[1]) cap[0] = cap[1];
	if (!o[3] && n[3]) cap[0] &= ~CAP_FS;
	if (o[3] && !n[3]) cap[0] |= cap[1] & CAP_FS;
}

static long capget(uint32_t *hd, uint32_t *d) {
	int v1 = hd[0] == 0x19980330, pid = (int)hd[1];
	uint64_t c[3] = {lx_cred.cap[0], lx_cred.cap[1], lx_cred.cap[2]};
	if (!v1 && hd[0] != 0x20071026 && hd[0] != 0x20080522) { hd[0] = 0x20080522; return d ? -22 : 0; }
	if (pid < 0) return -22;
	if (pid && pid != lx_getpid() && !lx_find_thread(pid)) {
		long id = lk_getcred(pid);  // shortcut: guessed from its user
		if (id < 0) return -3;
		c[0] = c[1] = id >> 32 ? 0 : LX_CAP_ALL;
		c[2] = 0;
	}
	for (int k = 0; d && k < (v1 ? 1 : 2); k++) for (int i = 0; i < 3; i++) d[3 * k + i] = (uint32_t)(c[i] >> 32 * k);
	return 0;
}

static long capset(uint32_t *hd, const uint32_t *d) {
	int v1 = hd[0] == 0x19980330;
	if (!v1 && hd[0] != 0x20071026 && hd[0] != 0x20080522) { hd[0] = 0x20080522; return -22; }
	if (hd[1] && (int)hd[1] != lx_getpid() && (int)hd[1] != lx_self()->tid) return -1;
	uint64_t n[3], *c = lx_cred.cap, bound = LX_CAP_ALL & ~lx_self()->sched.capdrop;
	for (int i = 0; i < 3; i++) n[i] = (d[i] | (v1 ? 0 : (uint64_t)d[3 + i] << 32)) & LX_CAP_ALL;
	if ((!lx_capable(CAP_SETPCAP) && n[2] & ~(c[2] | c[1])) || n[2] & ~(c[2] | bound) || n[1] & ~c[1] || n[0] & ~n[1]) return -1;
	memcpy(c, n, sizeof n);
	c[3] &= n[1] & n[2];
	return 0;
}

static long set_id(uint32_t *c, int mode, uint64_t a0, uint64_t a1, uint64_t a2) {
	struct lx_cred was = lx_cred;
	long r = set_id_(c, mode, a0, a1, a2);
	if (!r && c == lx_cred.u) caps_setuid(was.u, lx_cred.u);
	if (memcmp(was.u, lx_cred.u, sizeof was.u) || memcmp(was.g, lx_cred.g, sizeof was.g)) lk_setcred();
	return r;
}
static long set_id_(uint32_t *c, int mode, uint64_t a0, uint64_t a1, uint64_t a2) {
	uint32_t r = (uint32_t)a0, e = (uint32_t)a1, sv = (uint32_t)a2, none = 0xffffffffu;
	int priv = lx_capable(c == lx_cred.u ? CAP_SETUID : CAP_SETGID);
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
	struct lx_thread *t = lx_self();
	if (t && lx_prctl_nnp(t)) setid = 0;
	if (setid & 04000) lx_cred.u[1] = lx_cred.u[3] = uid;
	if (setid & 02000) lx_cred.g[1] = lx_cred.g[3] = gid;
	if (t) t->sched.prctl &= ~(uint32_t)(P_NODUMP | P_KEEPCAPS), t->sched.securebits &= ~(uint32_t)KEEP_CAPS;  // execve resets them
	lx_cred.u[2] = lx_cred.u[1];
	lx_cred.g[2] = lx_cred.g[1];
	// root gets everything in the bounding set, others keep the ambient ones. shortcut: no capabilities on files
	uint64_t *cap = lx_cred.cap;
	int root = !(t && t->sched.securebits & NOROOT) && (!lx_cred.u[0] || !lx_cred.u[1]);
	if (setid) cap[3] = 0;
	cap[1] = root ? (LX_CAP_ALL & ~(t ? t->sched.capdrop : 0)) | cap[2] : cap[3];
	cap[0] = root && !lx_cred.u[1] ? cap[1] : cap[3];
	if (memcmp(was.u, lx_cred.u, sizeof was.u) || memcmp(was.g, lx_cred.g, sizeof was.g)) lk_setcred();
}

// The kernel log (dmesg, klogd): the boot lines, the same for every process. shortcut: nothing is added later, and
// clearing is this process's.
#define LOG_BUF 16384
static long syslog_(int op, char *buf, int len) {
	if (!lx_capable(CAP_SYSLOG) && op != 3 && op != 10) return -1;
	char log[1024];
	uint64_t total = 0, avail = 0;
	lx_meminfo(&total, &avail);
	int n = snprintf(log, sizeof log, "<5>[    0.000000] Linux version 6.6.0-fairyland (lxk) #1 SMP\n"
	                 "<6>[    0.000000] CPU: %ld processors\n<6>[    0.000000] Memory: %lluK\n<6>[    0.000000] Run /sbin/init as init process\n",
	                 sysconf(_SC_NPROCESSORS_ONLN), (unsigned long long)(total >> 10));
	switch (op) {
	case 0: case 1: case 6: case 7: return 0;
	case 8: return len < 1 || len > 8 ? -22 : 0;
	case 10: return LOG_BUF;
	case 5: cleared = 1; return 0;
	case 9: return read_done ? 0 : n;
	case 2: case 3: case 4: {
		if (!buf || len < 0) return -22;
		if (!len) return 0;
		if (op == 2 && read_done) {  // waits for more, which does not come
			for (;;) {
				if (lx_signal_deliverable(lx_self())) return -4;
				usleep(10000);
			}
		}
		if (cleared && op != 2) return 0;
		int k = len < n ? len : n;
		memcpy(buf, log + n - k, (size_t)k);
		if (op == 2) read_done = 1;
		if (op == 4) cleared = 1;
		return k;
	}
	}
	return -22;
}

// prctl. What only the process itself asks about is kept in its (first) thread's lx_sched, which new threads and
// processes inherit; what a kernel without the feature (or arm64) does not have is EINVAL.
static long prctl_(const uint64_t *a) {
	struct lx_thread *t = lx_self();
	struct lx_sched *s = &t->sched;
	int op = (int)a[0];
	uint64_t a2 = a[1];
	switch (op) {
	case 1: return a2 > 64 ? -22 : lk_prctl(1, (int)a2);  // SET_PDEATHSIG
	case 36: return lk_prctl(36, a2 != 0);                // SET_CHILD_SUBREAPER
	case 2: case 37: {  // the gets: into *arg2
		long v = lk_prctl(op, 0);
		if (v >= 0) *(int32_t *)a2 = (int32_t)v;
		return v < 0 ? v : 0;
	}
	case 3: return !(s->prctl & P_NODUMP);
	case 4: if (a2 > 1) return -22; s->prctl = a2 ? s->prctl & ~P_NODUMP : s->prctl | P_NODUMP; return 0;
	case 7: return !!(s->prctl & P_KEEPCAPS);
	case 8: if (a2 > 1) return -22; s->prctl = a2 ? s->prctl | P_KEEPCAPS : s->prctl & ~P_KEEPCAPS; return 0;
	case 13: return 0;                      // GET_TIMING: statistical
	case 14: return a2 ? -22 : 0;
	case 15: {  // SET_NAME: the calling thread's (shortcut: a vfork child's own name is not kept)
		char name[16] = {0};
		snprintf(name, sizeof name, "%.15s", (const char *)a2);
		if (!t->vfork) lx_thread_set_comm(t->tid, name);
		return 0;
	}
	case 16: {
		char name[16] = {0};
		lx_thread_comm(t->tid, name);
		memcpy((char *)a2, name, 16);
		return 0;
	}
	case 21: return t->seccomp;              // GET_SECCOMP (in strict mode this call is the end)
	case 22: return a2 == 1 ? lx_seccomp(0, 0, NULL) : a2 == 2 ? lx_seccomp(1, 0, (const void *)a[2]) : -22;  // SET_SECCOMP
	case 23: return a2 > 40 ? -22 : !(s->capdrop >> a2 & 1);  // CAPBSET_READ
	case 24: if (a2 > 40) return -22; if (!lx_capable(CAP_SETPCAP)) return -1; s->capdrop |= 1ull << a2; return 0;
	case 27: return s->securebits;
	case 28: if (!lx_capable(CAP_SETPCAP)) return -1; if (a2 > 0xff) return -1; s->securebits = (uint32_t)a2; return 0;
	case 29: s->slack = a2; return 0;                            // SET_TIMERSLACK, 0: the default
	case 30: return s->slack ? (long)s->slack : 50000;
	case 31: case 32: return 0;                                  // TASK_PERF_EVENTS_*: none
	case 33:  // MCE_KILL: kept
		if (a2 > 1 || (a2 == 1 && a[2] > 2) || a[3] || a[4] || (!a2 && a[2])) return -22;
		s->prctl = (s->prctl & ~(3u << P_MCE)) | (uint32_t)(a2 ? (a[2] + 1) % 3 : 0) << P_MCE;
		return 0;
	case 34: return a2 || a[2] || a[3] || a[4] ? -22 : (long)(((s->prctl >> P_MCE & 3) + 2) % 3);  // LATE 0, EARLY 1, DEFAULT 2
	case 38: if (a2 != 1 || a[2] || a[3] || a[4]) return -22; s->prctl |= P_NNP; return 0;
	case 39: return a2 || a[2] || a[3] || a[4] ? -22 : !!(s->prctl & P_NNP);
	case 40: *(uint64_t *)a2 = t->clear_child_tid; return 0;     // GET_TID_ADDRESS
	case 41: if (a[2] || a[3] || a[4]) return -22; s->prctl = a2 ? s->prctl | P_THP : s->prctl & ~P_THP; return 0;
	case 42: return a2 || a[2] || a[3] || a[4] ? -22 : !!(s->prctl & P_THP);
	case 47: {  // CAP_AMBIENT: IS_SET 1, RAISE 2 (what is permitted and inheritable), LOWER 3, CLEAR_ALL 4
		uint64_t *cap = lx_cred.cap, bit = 1ull << (a[2] & 63);
		if (a2 == 4) { if (a[2] || a[3] || a[4]) return -22; cap[3] = 0; return 0; }
		if (a2 < 1 || a2 > 3 || a[2] > 40 || a[3] || a[4]) return -22;
		if (a2 == 1) return !!(cap[3] & bit);
		if (a2 == 2 && (!(cap[1] & cap[2] & bit) || s->securebits & NO_AMBIENT)) return -1;
		cap[3] = a2 == 2 ? cap[3] | bit : cap[3] & ~bit;
		return 0;
	}
	case 0x53564d41: {  // SET_VMA_ANON_NAME (arg2 0), shown in /proc/PID/maps
		uint64_t addr = a[2], len = a[3];
		const char *name = (const char *)a[4];
		if (a2 || (addr & 0x3fff) || addr + len < addr) return -22;
		if (name) {
			size_t n = strnlen(name, 80);
			if (n == 80) return -22;
			for (size_t i = 0; i < n; i++) if (name[i] < 32 || name[i] > 126 || strchr("\\`$[]", name[i])) return -22;
		}
		len = (len + 0x3fff) & ~0x3fffull;
		if (!len) return 0;
		if (!lx_vm_covered(addr, addr + len)) return -12;
		lx_vma_name(addr, len, name);
		return 0;
	}
	}
	return -22;
}

long sys_misc(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	uint64_t *a = r->x;
	switch (nr) {
	case 90: return capget((uint32_t *)a[0], (uint32_t *)a[1]);
	case 91: return capset((uint32_t *)a[0], (const uint32_t *)a[1]);
	case 167: return prctl_(a);
	case 277: return lx_seccomp((uint32_t)a[0], (uint32_t)a[1], (const void *)a[2]);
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
		// (an app may only raise its nice value); the guest sees the value it set
		int which = (int)a[0], who = (int)a[1], v = (int)a[2];
		if (which < 0 || which > 2) return -22;
		if (!which && (!who || lx_find_thread(who))) {  // shortcut: a thread's is its process's
			if (nr == 141) return 20 - lx_nice_get();
			who = lx_getpid();
		}
		return lk_nice(which, who, nr == 140, v < -20 ? -20 : v > 19 ? 19 : v);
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
		uint32_t *c = nr == 151 ? lx_cred.u : lx_cred.g, old = c[3], v = (uint32_t)r->x[0], o[4];
		memcpy(o, lx_cred.u, sizeof o);
		if (v != 0xffffffffu && (lx_capable(nr == 151 ? CAP_SETUID : CAP_SETGID) || v == c[0] || v == c[1] || v == c[2] || v == c[3])) c[3] = v;
		if (c[3] != old) { if (nr == 151) caps_setuid(o, lx_cred.u); lk_setcred(); }
		return old;
	}
	case 159: {  // setgroups(n, list); kept sorted, as Linux
		if (!lx_capable(CAP_SETGID)) return -1;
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
	case 161: case 162:  // sethostname, setdomainname(name, len)
		if (!lx_capable(CAP_SYS_ADMIN)) return -1;
		if ((int)a[1] < 0 || (int)a[1] > 64) return -22;
		lk_uts_set(nr == 162, (const char *)a[0], (size_t)(int)a[1]);
		return 0;
	case 113: return lx_clock_gettime((long)a[0], (void *)a[1]);
	case 114: {  // clock_getres
		long id = (int)a[0];
		if (is_cpu_clock(id)) {
			uint64_t ns;
			long e = cpu_clock(id, &ns);
			if (!e && a[1]) ts_put((uint64_t *)a[1], 1);
			return e;
		}
		clockid_t c = clock_of(id);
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
			if (a[1]) ((uint64_t *)a[1])[4] = cpu_kids[2];
		} else if (who == 1) {
			if (thread_cpu(pthread_mach_thread_np(pthread_self()), us)) return -22;
			lx_rusage_put((uint64_t *)a[1], us, NULL);
		} else return -22;
		return 0;
	}
	case 169: {  // gettimeofday(tv, tz); Darwin's tv_usec has 32 bits only
		struct timeval tv;
		gettimeofday(&tv, NULL);
		if (a[0]) ((int64_t *)a[0])[0] = tv.tv_sec, ((int64_t *)a[0])[1] = tv.tv_usec;
		if (a[1]) *(uint64_t *)a[1] = 0;
		return 0;
	}
	case 101: case 115: {  // nanosleep(req, rem), clock_nanosleep(clock, flags, req, rem)
		int absolute = nr == 115 && (a[1] & 1);
		struct timespec t = *(const struct timespec *)a[nr == 101 ? 0 : 2];
		long clk = nr == 115 ? (long)(int)a[0] : 1;
		if (clk >= 4 && clk <= 6) return -95;  // MONOTONIC_RAW, the COARSE ones: not to sleep on
		if (clk == 10 || clk > 11) return -22;
		if (is_cpu_clock(clk)) {  // until the clock gets there; shortcut: looks every 1-10 ms
			uint64_t now, end;
			if (clk == 3) return -22;
			long e = cpu_clock(clk, &now);
			if (e) return e;
			if (!ts_valid(&t)) return -22;
			end = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec + (absolute ? 0 : now);
			while (!cpu_clock(clk, &now) && now < end) {
				if (lx_signal_deliverable(lx_self())) return -4;
				uint64_t d = end - now;
				struct timespec nap = {0, d > 10000000 ? 10000000 : d < 1000000 ? 1000000 : (long)d};
				nanosleep(&nap, NULL);
			}
			return 0;
		}
		if (absolute && (clk == 0 || clk == 8) && ts_valid(&t)) {  // the wall clock, which may be set meanwhile
			for (;;) {
				uint64_t now = clock_gettime_nsec_np(CLOCK_REALTIME), end = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
				if (now >= end) return 0;
				uint64_t d = end - now > 100000000 ? 100000000 : end - now;
				struct timespec nap = {0, (long)d};
				if (lx_nap(&nap, NULL)) return lx_err(errno);
			}
		}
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
		return lx_nap(&t, rem) ? lx_err(errno) : 0;
	}
	case 124: sched_yield(); return 0;
	case 278: {  // getrandom(buf, n, flags): NONBLOCK 1, RANDOM 2, INSECURE 4
		if (a[2] & ~7ull || (a[2] & 6) == 6) return -22;
		uint8_t b[256];  // not straight into guest memory: a fault there would leave libsystem's lock held
		size_t n = a[1] < 0x1ffffff ? a[1] : 0x1ffffff;
		for (size_t i = 0, k; i < n; i += k) {
			k = n - i < sizeof b ? n - i : sizeof b;
			arc4random_buf(b, k);
			memcpy((uint8_t *)a[0] + i, b, k);
		}
		return (long)n;
	}
	case 163: case 164: case 261: return lx_sys_rlimit(nr, r);  // getrlimit, setrlimit, prlimit64
	case 179: {  // sysinfo
		memset((void *)a[0], 0, 112);
		uint64_t *s = (uint64_t *)a[0];
		s[0] = now_ns() / 1000000000u;  // uptime, the /proc/uptime clock (busybox ps ELAPSED = uptime - starttime)
		double load[3] = {0};
		getloadavg(load, 3);
		for (int i = 0; i < 3; i++) s[1 + i] = (uint64_t)(load[i] * 65536);
		lx_meminfo(&s[4], &s[5]);  // totalram, freeram
		int fd = -1;
		long n = lk_procinfo(0, 0, &fd);  // guest processes (threads aside)
		if (fd >= 0) close(fd);
		((uint16_t *)a[0])[40] = (uint16_t)(n > 0 ? n : 1);
		((uint32_t *)a[0])[26] = 1;       // mem_unit
		return 0;
	}
	case 116: return syslog_((int)a[0], (char *)a[1], (int)a[2]);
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
		int ms = t ? ms_of(*t) : -1;
		struct timespec dls, *dl = NULL;
		if (ms > 0) dls = mono_after(*t), dl = &dls;
		const uint64_t *sm = a[5] ? *(const uint64_t **)a[5] : NULL;
		long rc = lx_sigmask_begin(sm, a[5] ? ((const uint64_t *)a[5])[1] : 8);
		long v = rc ? rc : poll_(hp, (nfds_t)k, gfd, 1, ms, dl), err = v < 0 ? v : 0;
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
		return itimer((int)a[0], nr == 103 ? (const uint64_t *)a[1] : NULL, out);
	}
	case 107: case 108: case 109: case 110: case 111: return posix_timer(nr, a);
	case 73: {  // ppoll(fds, n, timeout, sigmask): pollfd's layout and the POLL* bits up to 0x80 match Darwin
		const struct timespec *t = (const struct timespec *)a[2];
		if (t && !ts_valid(t)) return -22;
		int ms = t ? ms_of(*t) : -1;
		struct timespec dls, *dl = NULL;
		if (ms > 0) dls = mono_after(*t), dl = &dls;
		struct pollfd *g = (struct pollfd *)a[0], hp[1024];  // LX_MAXFD
		nfds_t n = (nfds_t)a[1];
		int shut = 0;  // fds that are not open: an event each
		if (n > 1024 || n > lx_rlim_cur(7)) return -22;
		for (nfds_t i = 0; i < n; i++) {
			hp[i] = (struct pollfd){.fd = g[i].fd < 0 ? -1 : lx_fd_host(g[i].fd), .events = ev_in(g[i].events)};
			shut += g[i].fd >= 0 && hp[i].fd < 0;
		}
		if (shut) ms = 0;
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
		long v = poll_(hp, n, (const int *)g, 2, ms, dl), err = v < 0 ? v : 0;
		put_left(a[2], dl, !err && !v && !shut);
		if (err) return lx_sigmask_end(sm, err);
		lx_sigmask_end(sm, v);
		for (nfds_t i = 0; i < n; i++) g[i].revents = g[i].fd >= 0 && hp[i].fd < 0 ? POLLNVAL : ev_out(g[i].events, hp[i].revents);
		return v + shut;
	}
	case 283: case 293: return -38;  // membarrier, rseq
	}
	*handled = 0;
	return 0;
}
