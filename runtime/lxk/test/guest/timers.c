// Timers: POSIX timers (SIGEV_SIGNAL with siginfo, periodic + overrun-free ticks, TIMER_ABSTIME, SIGEV_THREAD via
// musl's SIGEV_THREAD_ID + sigwaitinfo), and alarm() surviving execve (Linux keeps ITIMER_REAL, drops POSIX timers).
// Prints "timers ok".
#include <errno.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c, ...) do { if (!(c)) { printf("timers FAIL: " __VA_ARGS__); printf("\n"); fflush(stdout); exit(1); } } while (0)

static volatile sig_atomic_t hits, code, val;
static void h_info(int s, siginfo_t *si, void *uc) { hits++; code = si->si_code; val = si->si_value.sival_int; }
static void h_alrm(int s) { hits++; }
static _Atomic int thread_calls;
static void notify(union sigval v) { if (v.sival_int == 77) thread_calls++; }

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void wait_hits(int n, double max) {  // until n signals arrived or max seconds passed
	double end = now() + max;
	while (hits < n && now() < end) usleep(2000);
}

// exec'd: an alarm armed before execve must still be pending, and fire; the POSIX timer must be gone
static int helper(const char *id) {
	struct itimerval cur;
	getitimer(ITIMER_REAL, &cur);
	long ms = cur.it_value.tv_sec * 1000 + cur.it_value.tv_usec / 1000;
	CHECK(ms > 0 && ms <= 1000, "alarm after exec: %ld ms left", ms);
	struct itimerspec ts;
	CHECK(timer_gettime((timer_t)strtol(id, NULL, 0), &ts) == -1 && errno == EINVAL, "POSIX timer kept across exec");
	signal(SIGALRM, h_alrm);
	sigset_t none;
	sigemptyset(&none);
	double t0 = now();
	while (!hits && now() - t0 < 3) sigsuspend(&none);
	CHECK(hits == 1, "SIGALRM after exec not delivered");
	return 0;
}

int main(int argc, char **argv) {
	if (argc > 2 && !strcmp(argv[1], "helper")) return helper(argv[2]);

	// SIGEV_SIGNAL, one-shot: SA_SIGINFO handler sees SI_TIMER and sigev_value
	struct sigaction sa = {.sa_sigaction = h_info, .sa_flags = SA_SIGINFO};
	sigaction(SIGUSR1, &sa, NULL);
	struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1, .sigev_value.sival_int = 42};
	timer_t t;
	CHECK(timer_create(CLOCK_MONOTONIC, &ev, &t) == 0, "timer_create errno %d", errno);
	struct itimerspec it = {{0, 0}, {0, 20000000}}, cur;
	CHECK(timer_settime(t, 0, &it, NULL) == 0, "timer_settime errno %d", errno);
	timer_gettime(t, &cur);
	CHECK(cur.it_value.tv_sec == 0 && cur.it_value.tv_nsec > 0 && cur.it_value.tv_nsec <= 20000000, "gettime %ld", cur.it_value.tv_nsec);
	wait_hits(1, 2);
	CHECK(hits == 1 && code == SI_TIMER && val == 42, "one-shot: hits %d code %d val %d", (int)hits, (int)code, (int)val);

	// periodic 10 ms for ~100 ms, then disarm
	hits = 0;
	it = (struct itimerspec){{0, 10000000}, {0, 10000000}};
	timer_settime(t, 0, &it, NULL);
	wait_hits(5, 2);
	timer_settime(t, 0, &(struct itimerspec){0}, &cur);
	CHECK(hits >= 5 && cur.it_interval.tv_nsec == 10000000, "periodic: hits %d", (int)hits);
	int h = hits;
	usleep(50000);
	CHECK(hits == h, "disarmed timer still fires");

	// TIMER_ABSTIME on CLOCK_REALTIME
	hits = 0;
	timer_t rt;
	CHECK(timer_create(CLOCK_REALTIME, &ev, &rt) == 0, "timer_create realtime");
	struct timespec w;
	clock_gettime(CLOCK_REALTIME, &w);
	w.tv_nsec += 30000000;
	if (w.tv_nsec >= 1000000000) { w.tv_sec++; w.tv_nsec -= 1000000000; }
	it = (struct itimerspec){{0, 0}, w};
	timer_settime(rt, TIMER_ABSTIME, &it, NULL);
	wait_hits(1, 2);
	CHECK(hits == 1, "abstime: hits %d", (int)hits);
	timer_delete(rt);
	CHECK(timer_settime(rt, 0, &it, NULL) == -1 && errno == EINVAL, "deleted timer settable");

	// SIGEV_THREAD: musl runs notify on its own thread (SIGEV_THREAD_ID + sigwaitinfo for SI_TIMER)
	struct sigevent te = {.sigev_notify = SIGEV_THREAD, .sigev_notify_function = notify, .sigev_value.sival_int = 77};
	timer_t tt;
	CHECK(timer_create(CLOCK_MONOTONIC, &te, &tt) == 0, "timer_create SIGEV_THREAD errno %d", errno);
	it = (struct itimerspec){{0, 10000000}, {0, 10000000}};
	timer_settime(tt, 0, &it, NULL);
	double end = now() + 2;
	while (thread_calls < 3 && now() < end) usleep(5000);
	timer_delete(tt);
	CHECK(thread_calls >= 3, "SIGEV_THREAD: %d calls", thread_calls);

	// alarm across execve (fork child: a POSIX timer and an alarm, then exec the helper)
	fflush(stdout);
	pid_t p = fork();
	if (p == 0) {
		timer_t ct;
		CHECK(timer_create(CLOCK_MONOTONIC, &ev, &ct) == 0, "child timer_create errno %d", errno);
		char id[32];
		snprintf(id, sizeof id, "%ld", (long)(intptr_t)ct);
		alarm(1);
		execl("/proc/self/exe", argv[0], "helper", id, (char *)NULL);
		execl(argv[0], argv[0], "helper", id, (char *)NULL);
		_exit(2);
	}
	int st;
	waitpid(p, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "exec helper status %#x", st);
	timer_delete(t);
	puts("timers ok");
	return 0;
}
