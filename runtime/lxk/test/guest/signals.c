// lxk guest test: signal delivery at syscall return (raise), on a fault (SIGSEGV + siglongjmp), on an alternate
// stack, asynchronously into a thread spinning in guest code (pthread_kill), after unblocking, SIGPIPE, and
// register/FP state surviving a handler.
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>
#include <sys/syscall.h>

static volatile int norest_hits;
static void norest_handler(int s) { (void)s; norest_hits++; }

static volatile sig_atomic_t got, spin_stop;
static sigjmp_buf jb;
static char alt[65536];
static volatile int on_alt;

static void h_usr1(int s) { got = s; }
static void h_segv(int s, siginfo_t *si, void *uc) { (void)uc; got = s; siglongjmp(jb, (int)(long)si->si_addr); }
static void h_alt(int s) { char c; on_alt = &c >= alt && &c < alt + sizeof alt; got = s; }
static void h_stop(int s) { (void)s; spin_stop = 1; }
static void h_fp(int s) { volatile double x = 1.5; for (int i = 0; i < 10; i++) x = x * 3.25 - 1; got = s + (int)(x > 0); }

static void *spinner(void *arg) { (void)arg; while (!spin_stop) {} return NULL; }

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); return 1; } } while (0)

int main(void) {
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = h_usr1;
	sigaction(SIGUSR1, &sa, NULL);
	raise(SIGUSR1);
	CHECK(got == SIGUSR1, "raise: got %d", got);

	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = h_segv;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	got = 0;
	int r = sigsetjmp(jb, 1);
	if (!r) { *(volatile int *)0x40 = 1; CHECK(0, "no fault"); }
	CHECK(got == SIGSEGV && r == 0x40, "segv: got %d addr %#x", got, r);

	stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt};
	sigaltstack(&ss, NULL);
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = h_alt;
	sa.sa_flags = SA_ONSTACK;
	sigaction(SIGUSR2, &sa, NULL);
	got = 0;
	raise(SIGUSR2);
	CHECK(got == SIGUSR2 && on_alt, "altstack: got %d on_alt %d", got, on_alt);

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = h_stop;
	sigaction(SIGHUP, &sa, NULL);
	pthread_t th;
	pthread_create(&th, NULL, spinner, NULL);
	usleep(20000);
	pthread_kill(th, SIGHUP);
	pthread_join(th, NULL);
	CHECK(spin_stop, "async");

	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	sigprocmask(SIG_BLOCK, &m, NULL);
	got = 0;
	raise(SIGUSR1);
	CHECK(got == 0, "blocked signal delivered");
	sigpending(&m);
	CHECK(sigismember(&m, SIGUSR1), "not pending");
	sigprocmask(SIG_UNBLOCK, &m, NULL);
	CHECK(got == SIGUSR1, "unblock: got %d", got);

	signal(SIGPIPE, SIG_IGN);
	int p[2];
	pipe(p);
	close(p[0]);
	errno = 0;
	CHECK(write(p[1], "x", 1) == -1 && errno == EPIPE, "EPIPE: errno %d", errno);
	signal(SIGPIPE, h_usr1);
	got = 0;
	write(p[1], "x", 1);
	CHECK(got == SIGPIPE, "SIGPIPE handler: got %d", got);

	signal(SIGALRM, h_fp);
	volatile double d = 0.1;
	double acc = 0;
	for (int i = 0; i < 1000; i++) { acc += d * i; if (i == 500) raise(SIGALRM); }
	CHECK(acc > 49949.9 && acc < 49950.1 && got == SIGALRM + 1, "fp across handler: %f got %d", acc, got);

	// alarm (ITIMER_REAL): SIGALRM interrupts a blocking read (no SA_RESTART: EINTR), and setitimer rearms
	{
		struct sigaction sa = {.sa_handler = h_usr1};  // records the signal in got
		sigaction(SIGALRM, &sa, NULL);
		int pf[2];
		pipe(pf);
		got = 0;
		alarm(1);
		char c;
		ssize_t r = read(pf[0], &c, 1);
		CHECK(r == -1 && errno == EINTR && got == SIGALRM, "alarm: read %zd errno %d got %d", r, errno, (int)got);
		struct itimerval it = {{0, 50000}, {0, 50000}}, cur;
		setitimer(ITIMER_REAL, &it, NULL);
		int n = 0;
		for (int i = 0; i < 4; i++) { got = 0; if (read(pf[0], &c, 1) < 0 && got == SIGALRM) n++; }
		setitimer(ITIMER_REAL, &(struct itimerval){0}, &cur);
		CHECK(n == 4 && cur.it_interval.tv_usec == 50000, "itimer: %d ticks, interval %ld", n, (long)cur.it_interval.tv_usec);
		close(pf[0]); close(pf[1]);
	}

	{  // CTR_EL0 is readable at EL0 on Linux (iOS traps it: lxk emulates). Bit 31 is RES1; line sizes nonzero.
		uint64_t ctr;
		__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
		CHECK((ctr >> 31 & 1) && (ctr & 15) && (ctr >> 16 & 15), "ctr_el0 %#llx", (unsigned long long)ctr);
	}

	{  // a handler installed without SA_RESTORER (as Go does) returns through the vDSO's __kernel_rt_sigreturn
		struct { void (*h)(int); unsigned long flags; void (*r)(void); uint64_t mask; } ka = {norest_handler, 0, 0, 0};
		if (syscall(SYS_rt_sigaction, SIGURG, &ka, 0, 8)) { printf("FAIL rt_sigaction: %d\n", errno); return 1; }
		raise(SIGURG);
		raise(SIGURG);
		if (norest_hits != 2) { printf("FAIL no-restorer handler ran %d times\n", norest_hits); return 1; }
	}
	puts("signals ok");
	return 0;
}
