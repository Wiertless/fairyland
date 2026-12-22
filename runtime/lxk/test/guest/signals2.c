// lxk guest test: sigsuspend restores the mask when the waking signal is ignored, rt_sigtimedwait (hit, timeout,
// siginfo), sigqueue payload, tkill si_code, sigaltstack SS_ONSTACK, ignoring discards pending.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __GLIBC__  // its sigtimedwait calls it SI_USER
#define TKILL_CODE SI_USER
#else
#define TKILL_CODE SI_TKILL
#endif

static volatile int got, code, val, onstk;
static char alt[65536];
static void h(int s, siginfo_t *si, void *uc) { (void)uc; got = s; code = si->si_code; val = si->si_value.sival_int; }
static void h_alt(int s) { stack_t o; sigaltstack(NULL, &o); onstk = o.ss_flags & SS_ONSTACK; got = s; }
static void nop(int s) { (void)s; }
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); return 1; } } while (0)

int main(void) {
	struct sigaction sa = {.sa_sigaction = h, .sa_flags = SA_SIGINFO};
	sigaction(SIGUSR1, &sa, NULL);

	sigset_t b, e, o;
	sigemptyset(&b); sigaddset(&b, SIGUSR1); sigaddset(&b, SIGUSR2);
	sigprocmask(SIG_BLOCK, &b, NULL);

	// sigqueue payload + si_code
	union sigval sv = {.sival_int = 1234};
	CHECK(sigqueue(getpid(), SIGUSR1, sv) == 0, "sigqueue errno %d", errno);
	CHECK(got == 0, "delivered while blocked");
	sigemptyset(&e); sigaddset(&e, SIGUSR1);
	siginfo_t si;
	struct timespec to = {1, 0};
	CHECK(sigtimedwait(&e, &si, &to) == SIGUSR1, "sigtimedwait hit errno %d", errno);
	CHECK(si.si_code == SI_QUEUE && si.si_value.sival_int == 1234, "info code %d val %d", si.si_code, si.si_value.sival_int);
	CHECK(got == 0, "sigtimedwait must consume, not deliver");

	// timeout
	to = (struct timespec){0, 20000000};
	errno = 0;
	CHECK(sigtimedwait(&e, NULL, &to) == -1 && errno == EAGAIN, "timeout errno %d", errno);

	// tkill: si_code SI_TKILL
	syscall(SYS_tkill, (int)gettid(), SIGUSR1);
	CHECK(sigtimedwait(&e, &si, &to) == SIGUSR1 && si.si_code == TKILL_CODE, "tkill code %d", si.si_code);

	// a pending signal that is ignored by default (SIGCHLD) does not end sigsuspend, one with a handler does; the mask
	// comes back
	signal(SIGUSR2, SIG_IGN);
	sigset_t none; sigemptyset(&none);
	sigset_t cb; sigemptyset(&cb); sigaddset(&cb, SIGCHLD);
	sigprocmask(SIG_BLOCK, &cb, NULL);
	raise(SIGCHLD);
	signal(SIGALRM, nop);
	struct itimerval it = {{0, 0}, {0, 200000}};
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	setitimer(ITIMER_REAL, &it, NULL);
	errno = 0;
	CHECK(sigsuspend(&none) == -1 && errno == EINTR, "sigsuspend errno %d", errno);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	CHECK(ms >= 190, "sigsuspend ended after %ld ms", ms);
	sigprocmask(SIG_BLOCK, NULL, &o);
	CHECK(sigismember(&o, SIGUSR1) && sigismember(&o, SIGCHLD), "mask not restored after suspend");

	// ignoring a pending signal discards it
	sigprocmask(SIG_UNBLOCK, &cb, NULL);
	raise(SIGUSR1);
	signal(SIGUSR1, SIG_IGN);
	sigpending(&o);
	CHECK(!sigismember(&o, SIGUSR1), "pending survived SIG_IGN");

	// SS_ONSTACK reported inside a handler
	stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
	sigaltstack(&ss, NULL);
	sa = (struct sigaction){.sa_handler = h_alt, .sa_flags = SA_ONSTACK};
	sigaction(SIGUSR2, &sa, NULL);
	sigprocmask(SIG_UNBLOCK, &b, NULL);
	got = 0;
	raise(SIGUSR2);
	CHECK(got == SIGUSR2 && onstk, "SS_ONSTACK: got %d flag %d", got, onstk);
	// SA_NOCLDWAIT: the child is reaped at exit, wait gives ECHILD
	sa = (struct sigaction){.sa_handler = nop, .sa_flags = SA_NOCLDWAIT};
	sigaction(SIGCHLD, &sa, NULL);
	if (fork() == 0) _exit(0);
	errno = 0;
	CHECK(wait(NULL) == -1 && errno == ECHILD, "NOCLDWAIT: errno %d", errno);
	(void)nop; (void)code; (void)val;
	puts("signals2 ok");
	return 0;
}
