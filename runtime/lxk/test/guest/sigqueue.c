// lxk guest test: signal queueing: real-time signals keep every siginfo in order (up to RLIMIT_SIGPENDING), standard
// ones coalesce with the first's, SIGCHLD names its child, across processes, through sigwaitinfo, handlers and
// signalfd; process signals reach a thread in sigwait; timer_create signals and overruns.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef sigev_notify_thread_id  // glibc; musl has it
#define sigev_notify_thread_id _sigev_un._tid
#endif
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)

static int nq;
static struct { int sig, code, val, pid; } q[64];
static void h(int s, siginfo_t *i, void *u) {
	(void)u;
	if (nq < 64) q[nq].sig = s, q[nq].code = i->si_code, q[nq].val = i->si_value.sival_int, q[nq].pid = i->si_pid, nq++;
}

static int take(const sigset_t *s, siginfo_t *i) {
	struct timespec z = {0, 0};
	return sigtimedwait(s, i, &z);
}
static int sq(int pid, int sig, int v) { return sigqueue(pid, sig, (union sigval){.sival_int = v}); }
static void reap(int pid) { int st; CHECK(waitpid(pid, &st, 0) == pid && st == 0); }

static void *waiter(void *arg) {
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR2);
	siginfo_t i;
	struct timespec to = {10, 0};
	CHECK(sigtimedwait(&s, &i, &to) == SIGUSR2);
	*(int *)arg = i.si_pid;
	return NULL;
}

int main(void) {
	alarm(30);
	int rt = SIGRTMIN + 1, rt2 = SIGRTMIN + 2;
	sigset_t all, one, old;
	sigemptyset(&all);
	sigaddset(&all, rt);
	sigaddset(&all, rt2);
	sigaddset(&all, SIGUSR1);
	sigaddset(&all, SIGUSR2);
	sigaddset(&all, SIGCHLD);
	CHECK(sigprocmask(SIG_BLOCK, &all, &old) == 0);
	siginfo_t i;

	// real-time: all of them, in order, lowest signal first
	CHECK(sq(getpid(), rt2, 20) == 0);
	for (int v = 1; v <= 3; v++) CHECK(sq(getpid(), rt, v) == 0);
	for (int v = 1; v <= 3; v++)
		CHECK(take(&all, &i) == rt && i.si_value.sival_int == v && i.si_code == SI_QUEUE && i.si_pid == getpid() && i.si_uid == getuid());
	CHECK(take(&all, &i) == rt2 && i.si_value.sival_int == 20);
	CHECK(take(&all, &i) == -1 && errno == EAGAIN);
	// kill queues real-time signals too
	CHECK(kill(getpid(), rt) == 0 && kill(getpid(), rt) == 0);
	CHECK(take(&all, &i) == rt && i.si_code == SI_USER && i.si_pid == getpid());
	CHECK(take(&all, &i) == rt && take(&all, &i) == -1);
	// standard: one, with the first's siginfo
	CHECK(sq(getpid(), SIGUSR1, 1) == 0 && sq(getpid(), SIGUSR1, 2) == 0 && kill(getpid(), SIGUSR1) == 0);
	sigset_t pend;
	CHECK(sigpending(&pend) == 0 && sigismember(&pend, SIGUSR1));
	CHECK(take(&all, &i) == SIGUSR1 && i.si_code == SI_QUEUE && i.si_value.sival_int == 1);
	CHECK(take(&all, &i) == -1);
	// RLIMIT_SIGPENDING (counted per user on Linux: only the failure and what got in are checked)
	struct rlimit rl;
	CHECK(getrlimit(RLIMIT_SIGPENDING, &rl) == 0);
	struct rlimit small = {8, rl.rlim_max};
	CHECK(setrlimit(RLIMIT_SIGPENDING, &small) == 0);
	int n = 0;
	while (n < 100 && sq(getpid(), rt, n) == 0) n++;
	CHECK(n <= 8 && errno == EAGAIN);
	for (int v = 0; v < n; v++) CHECK(take(&all, &i) == rt && i.si_value.sival_int == v);
	CHECK(kill(getpid(), rt) == 0 && take(&all, &i) == rt);  // kill never fails for it
	CHECK(setrlimit(RLIMIT_SIGPENDING, &rl) == 0);

	// handlers get them in order as well
	struct sigaction sa = {.sa_sigaction = h, .sa_flags = SA_SIGINFO | SA_RESTART};
	sigaction(rt, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	for (int v = 1; v <= 3; v++) CHECK(sq(getpid(), rt, v) == 0);
	sigemptyset(&one);
	sigaddset(&one, rt);
	CHECK(sigprocmask(SIG_UNBLOCK, &one, NULL) == 0);
	CHECK(nq == 3 && q[0].val == 1 && q[1].val == 2 && q[2].val == 3 && q[0].code == SI_QUEUE);
	CHECK(sigprocmask(SIG_BLOCK, &one, NULL) == 0);

	// across processes, queued in order with the sender's pid; SIGCHLD names the child
	int go[2];
	char c;
	CHECK(pipe(go) == 0);
	int parent = getpid(), pid = fork();
	if (!pid) {
		for (int v = 1; v <= 5; v++) CHECK(sq(parent, rt, v) == 0);
		CHECK(kill(parent, SIGUSR1) == 0);
		CHECK(write(go[1], "x", 1) == 1);
		_exit(7);
	}
	CHECK(read(go[0], &c, 1) == 1);
	for (int v = 1; v <= 5; v++) {
		struct timespec to = {5, 0};
		sigemptyset(&one);
		sigaddset(&one, rt);
		CHECK(sigtimedwait(&one, &i, &to) == rt && i.si_value.sival_int == v && i.si_pid == pid);
	}
	sigemptyset(&one);
	sigaddset(&one, SIGUSR1);
	CHECK(take(&one, &i) == SIGUSR1 && i.si_code == SI_USER && i.si_pid == pid);
	sigemptyset(&one);
	sigaddset(&one, SIGCHLD);
	CHECK(sigwaitinfo(&one, &i) == SIGCHLD && i.si_pid == pid && i.si_code == CLD_EXITED && i.si_status == 7);
	CHECK(waitpid(pid, NULL, 0) == pid);
	// to a child that has only just been forked
	pid = fork();
	if (!pid) {
		for (int v = 1; v <= 3; v++) {
			struct timespec to = {5, 0};
			sigemptyset(&one);
			sigaddset(&one, rt);
			CHECK(sigtimedwait(&one, &i, &to) == rt && i.si_value.sival_int == v && i.si_pid == parent);
		}
		_exit(0);
	}
	for (int v = 1; v <= 3; v++) CHECK(sq(pid, rt, v) == 0);
	reap(pid);
	take(&all, &i);  // its SIGCHLD

	// signalfd reads the same queue
	int fd = signalfd(-1, &all, SFD_NONBLOCK);
	CHECK(fd >= 0);
	struct signalfd_siginfo si[8];
	CHECK(read(fd, si, sizeof si) == -1 && errno == EAGAIN);
	CHECK(sq(getpid(), rt, 5) == 0 && sq(getpid(), rt, 6) == 0 && sq(getpid(), SIGUSR2, 9) == 0 && sq(getpid(), SIGUSR2, 10) == 0);
	struct pollfd pf = {fd, POLLIN, 0};
	CHECK(poll(&pf, 1, 0) == 1);
	CHECK(read(fd, &si[0], sizeof *si) == sizeof *si && si[0].ssi_signo == SIGUSR2 && si[0].ssi_int == 9 && si[0].ssi_code == SI_QUEUE);
	CHECK(poll(&pf, 1, 0) == 1);
	CHECK(read(fd, si, sizeof si) == 2 * sizeof *si);
	CHECK(si[0].ssi_signo == (unsigned)rt && si[0].ssi_int == 5 && si[1].ssi_int == 6 && si[0].ssi_pid == (unsigned)getpid());
	CHECK(poll(&pf, 1, 0) == 0);
	CHECK(read(fd, si, 10) == -1 && errno == EINVAL);
	// consumed elsewhere: not readable any more
	CHECK(sq(getpid(), rt, 1) == 0 && take(&all, &i) == rt);
	CHECK(read(fd, si, sizeof si) == -1 && errno == EAGAIN);
	CHECK(poll(&pf, 1, 0) == 0);
	// already pending when the signalfd is made
	CHECK(sq(getpid(), rt, 2) == 0);
	int fd2 = signalfd(-1, &all, 0);
	CHECK(fd2 >= 0 && read(fd2, si, sizeof si) == sizeof *si && si[0].ssi_int == 2);
	// a blocking read wakes for a child's SIGCHLD
	pid = fork();
	if (!pid) { usleep(50000); _exit(3); }
	CHECK(read(fd2, si, sizeof *si) == sizeof *si && si[0].ssi_signo == SIGCHLD && si[0].ssi_pid == (unsigned)pid &&
	      si[0].ssi_status == 3 && si[0].ssi_code == CLD_EXITED);
	CHECK(waitpid(pid, NULL, 0) == pid);
	close(fd);
	close(fd2);

	// a process signal reaches the thread that waits for it
	pthread_t th;
	int from = 0;
	CHECK(pthread_create(&th, NULL, waiter, &from) == 0);
	pid = fork();
	if (!pid) { usleep(50000); kill(parent, SIGUSR2); _exit(0); }
	CHECK(pthread_join(th, NULL) == 0 && from == pid);
	reap(pid);
	take(&all, &i);

	// timers: SI_TIMER with the value; expirations while the signal waits are overruns
	timer_t t;
	struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = rt, .sigev_value.sival_int = 77};
	CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
	struct itimerspec its = {{0, 10000000}, {0, 10000000}};
	CHECK(timer_settime(t, 0, &its, NULL) == 0);
	usleep(200000);
	sigemptyset(&one);
	sigaddset(&one, rt);
	CHECK(take(&one, &i) == rt && i.si_code == SI_TIMER && i.si_value.sival_int == 77);
	CHECK(i.si_overrun >= 5 && timer_getoverrun(t) == i.si_overrun);
	CHECK(timer_delete(t) == 0);
	while (take(&one, &i) == rt) {}
	// SIGEV_THREAD_ID: that thread only
	struct sigevent te = {.sigev_notify = 4 /* SIGEV_THREAD_ID */, .sigev_signo = rt, .sigev_value.sival_int = 8};
	te.sigev_notify_thread_id = (int)syscall(SYS_gettid);
	CHECK(timer_create(CLOCK_MONOTONIC, &te, &t) == 0);
	its = (struct itimerspec){{0, 0}, {0, 10000000}};
	CHECK(timer_settime(t, 0, &its, NULL) == 0);
	struct timespec to = {5, 0};
	CHECK(sigtimedwait(&one, &i, &to) == rt && i.si_value.sival_int == 8 && i.si_overrun == 0);
	CHECK(timer_delete(t) == 0);
	puts("sigqueue ok");
	return 0;
}
