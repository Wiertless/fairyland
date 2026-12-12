// Identity, time, random, limits, and the signal/process calls that are stubs until M2's later steps.
#include "lxk.h"
#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <stdlib.h>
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

long sys_misc(long nr, struct lx_regs *r, int *handled) {
	*handled = 1;
	uint64_t *a = r->x;
	switch (nr) {
	case 96: return getpid();  // set_tid_address: tid = pid (single thread)
	case 99: return 0;         // set_robust_list
	case 172: case 178: return getpid();
	case 173: return 1;        // getppid: init
	case 174: case 175: case 176: case 177: return 0;  // root inside the guest (fakefs owns real perms later)
	case 158: return 0;        // getgroups
	case 154: case 157: return 0;          // setpgid, setsid
	case 155: case 156: return getpid();   // getpgid, getsid
	case 160: {  // uname: struct new_utsname, 6 x 65 bytes
		static const char *f[6] = {"Linux", "fairyland", "6.6.0-fairyland", "#1 SMP", "aarch64", "(none)"};
		char *u = (char *)a[0];
		memset(u, 0, 6 * 65);
		for (int i = 0; i < 6; i++) strncpy(u + 65 * i, f[i], 64);
		return 0;
	}
	case 113: {  // clock_gettime
		clockid_t c = clock_of((long)a[0]);
		if (c == (clockid_t)-1) return -22;
		return clock_gettime(c, (struct timespec *)a[1]) ? lx_err(errno) : 0;
	}
	case 114: {  // clock_getres
		clockid_t c = clock_of((long)a[0]);
		if (c == (clockid_t)-1) return -22;
		return a[1] && clock_getres(c, (struct timespec *)a[1]) ? lx_err(errno) : 0;
	}
	case 169: return gettimeofday((struct timeval *)a[0], NULL) ? lx_err(errno) : 0;
	case 101: return nanosleep((const struct timespec *)a[0], (struct timespec *)a[1]) ? lx_err(errno) : 0;
	case 115: {  // clock_nanosleep
		struct timespec t = *(const struct timespec *)a[2];
		if (a[1] & 1) {  // TIMER_ABSTIME
			struct timespec now;
			clock_gettime(clock_of((long)a[0]), &now);
			t.tv_sec -= now.tv_sec; t.tv_nsec -= now.tv_nsec;
			if (t.tv_nsec < 0) { t.tv_nsec += 1000000000; t.tv_sec--; }
			if (t.tv_sec < 0) return 0;
		}
		return nanosleep(&t, NULL) ? lx_err(errno) : 0;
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
		s[4] = 4ull << 30; s[5] = 2ull << 30;  // totalram, freeram [VERIFY: report real numbers later]
		((uint32_t *)a[0])[26] = 1;            // mem_unit
		return 0;
	}
	case 73: {  // ppoll(fds, n, timeout, sigmask): pollfd layout and POLL* bits match Darwin
		const struct timespec *t = (const struct timespec *)a[2];
		int ms = t ? (int)(t->tv_sec * 1000 + t->tv_nsec / 1000000) : -1;
		int v = poll((struct pollfd *)a[0], (nfds_t)a[1], ms);
		return v < 0 ? lx_err(errno) : v;
	}
	// Signals: recorded nowhere yet (no delivery until the signal step of M2). [VERIFY: musl/busybox ok without]
	case 134:
		if (a[2]) memset((void *)a[2], 0, 32);
		return 0;
	case 135:
		if (a[2]) memset((void *)a[2], 0, 8);
		return 0;
	case 132: return 0;  // sigaltstack
	case 129: case 130: case 131: {  // kill/tkill/tgkill
		long sig = nr == 131 ? (long)a[2] : (long)a[1];
		extern void lxk_fatal_signal(int sig);
		if (sig == 0) return 0;
		lxk_fatal_signal((int)sig);  // self-directed fatal (abort): ends the guest
		return 0;
	}
	case 260: return -10;  // wait4: ECHILD (no processes yet)
	case 220: case 221: case 435: return -38;  // clone, execve, clone3: later in M2
	case 283: case 293: return -38;  // membarrier, rseq
	case 198: return -97;  // socket: EAFNOSUPPORT until networking (M4)
	}
	*handled = 0;
	return 0;
}
