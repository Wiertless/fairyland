// prctl as daemons and sandboxes use it, sysinfo, the kernel log (dmesg), connect() restarted after a handled
// signal. Prints "prctl ok".
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PR_SET_VMA_ANON_NAME
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif
#define CHECK(c) do { if (!(c)) { printf("prctl FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)
#define P(...) prctl_(__VA_ARGS__, 0, 0, 0, 0)
#define prctl_(a, b, c, d, e, ...) prctl(a, (unsigned long)(b), (unsigned long)(c), (unsigned long)(d), (unsigned long)(e))
#define ERR(call, e) do { errno = 0; long r_ = (call); if (r_ != -1 || errno != (e)) { \
	printf("prctl FAIL line %d: %s = %ld errno %d, want %d\n", __LINE__, #call, r_, errno, e); exit(1); } } while (0)

static void prctls(void) {
	int v = -1;
	CHECK(P(PR_GET_DUMPABLE) == 1 && !P(PR_SET_DUMPABLE, 0) && P(PR_GET_DUMPABLE) == 0 && !P(PR_SET_DUMPABLE, 1));
	ERR(P(PR_SET_DUMPABLE, 2), EINVAL);
	CHECK(P(PR_GET_KEEPCAPS) == 0 && !P(PR_SET_KEEPCAPS, 1) && P(PR_GET_KEEPCAPS) == 1 && !P(PR_SET_KEEPCAPS, 0));
	long slack = P(PR_GET_TIMERSLACK);
	CHECK(slack > 0 && !P(PR_SET_TIMERSLACK, 1000) && P(PR_GET_TIMERSLACK) == 1000);
	CHECK(!P(PR_SET_TIMERSLACK, 0) && P(PR_GET_TIMERSLACK) == slack);
	CHECK(P(PR_GET_THP_DISABLE) == 0 && !P(PR_SET_THP_DISABLE, 1) && P(PR_GET_THP_DISABLE) == 1);
	CHECK(P(PR_GET_NO_NEW_PRIVS) == 0);
	ERR(P(PR_SET_NO_NEW_PRIVS, 0), EINVAL);
	CHECK(!P(PR_SET_NO_NEW_PRIVS, 1) && P(PR_GET_NO_NEW_PRIVS) == 1);
	// inherited by a child
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) _exit(!(P(PR_GET_NO_NEW_PRIVS) == 1 && P(PR_GET_THP_DISABLE) == 1));
	int st;
	CHECK(waitpid(k, &st, 0) == k && st == 0);
	CHECK(P(PR_GET_SECCOMP) == 0);
	CHECK(P(PR_GET_SECUREBITS) == 0);
	if (getuid()) ERR(P(PR_SET_SECUREBITS, 1), EPERM);
	CHECK(P(PR_CAPBSET_READ, 0) == 1 && P(PR_CAPBSET_READ, 40) >= 0);
	ERR(P(PR_CAPBSET_READ, 64), EINVAL);
	if (getuid()) ERR(P(PR_CAPBSET_DROP, 0), EPERM);
	CHECK(P(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 0) == 0 && !P(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL));
	CHECK(!P(PR_CAP_AMBIENT, PR_CAP_AMBIENT_LOWER, 0));
	if (getuid()) ERR(P(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 0), EPERM);
	ERR(P(PR_CAP_AMBIENT, 99), EINVAL);
	CHECK(P(PR_GET_TIMING) == PR_TIMING_STATISTICAL);
	ERR(P(PR_SET_TIMING, PR_TIMING_TIMESTAMP), EINVAL);
	// x86-only and other absent features
#ifdef __aarch64__
	ERR(P(PR_GET_TSC, &v), EINVAL);
	ERR(P(PR_SET_TSC, 1), EINVAL);
	ERR(P(PR_GET_FPEMU, &v), EINVAL);
	ERR(P(PR_GET_ENDIAN, &v), EINVAL);
	ERR(P(PR_GET_UNALIGN, &v), EINVAL);
#endif
	ERR(P(0x12345), EINVAL);
	CHECK(P(PR_MCE_KILL_GET) == PR_MCE_KILL_DEFAULT);
	void *tid = 0;
	CHECK(!P(PR_GET_TID_ADDRESS, &tid) || errno == EINVAL);
	// names of anonymous memory
	void *m = mmap(NULL, 65536, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(m != MAP_FAILED);
	if (!P(PR_SET_VMA, PR_SET_VMA_ANON_NAME, m, 65536, "a name")) {  // (CONFIG_ANON_VMA_NAME)
		CHECK(!P(PR_SET_VMA, PR_SET_VMA_ANON_NAME, m, 65536, 0));
		ERR(P(PR_SET_VMA, PR_SET_VMA_ANON_NAME, m, 65536, "no[brackets]"), EINVAL);
		ERR(P(PR_SET_VMA, PR_SET_VMA_ANON_NAME, (char *)m + 1, 1, "x"), EINVAL);
		ERR(P(PR_SET_VMA, 1, m, 65536, "x"), EINVAL);
	}
}

static void sys(void) {
	struct sysinfo si;
	CHECK(!sysinfo(&si) && si.uptime > 0 && si.totalram > 0 && si.procs >= 1);
	int n = klogctl(10, NULL, 0);  // SYSLOG_ACTION_SIZE_BUFFER
	if (n < 0) return;             // a restricted host
	CHECK(n >= 4096);
	char *b = malloc((size_t)n + 1);
	int got = klogctl(3, b, n);    // SYSLOG_ACTION_READ_ALL
	CHECK(got > 0 && got <= n);
	b[got] = 0;
	CHECK(b[0] == '<' && strchr(b, '['));
	if (getuid()) ERR(klogctl(5, NULL, 0), EPERM);
	ERR(klogctl(99, NULL, 0), getuid() ? EPERM : EINVAL);
	free(b);
}

static volatile sig_atomic_t alarms;
static void on_alarm(int s) { alarms++; }

// a unix stream connect blocked on a full backlog is made again after a handled signal (SA_RESTART)
static void restart(void) {
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	strcpy(a.sun_path, "/tmp/prctl-conn.sock");
	unlink(a.sun_path);
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(!bind(s, (void *)&a, sizeof a) && !listen(s, 0));
	struct sigaction sa = {.sa_handler = on_alarm, .sa_flags = SA_RESTART};
	sigaction(SIGALRM, &sa, NULL);
	struct itimerval it = {{0, 100000}, {0, 100000}};
	setitimer(ITIMER_REAL, &it, NULL);
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		usleep(500000);
		for (int i = 0; i < 3; i++) close(accept(s, NULL, NULL));
		_exit(0);
	}
	int c[3];
	for (int i = 0; i < 3; i++) {
		c[i] = socket(AF_UNIX, SOCK_STREAM, 0);
		int r, tries = 0;
		// (lxk: Darwin refuses a connect to a full backlog instead of waiting)
		while ((r = connect(c[i], (void *)&a, sizeof a)) && errno == ECONNREFUSED && tries++ < 200) usleep(10000);
		CHECK(!r);
	}
	CHECK(alarms > 0);
	memset(&it, 0, sizeof it);
	setitimer(ITIMER_REAL, &it, NULL);
	int st;
	CHECK(waitpid(k, &st, 0) == k && st == 0);
	close(s);
	unlink(a.sun_path);
}

int main(void) {
	alarm(60);
	prctls();
	sys();
	alarm(0);
	restart();
	printf("prctl ok\n");
	return 0;
}
