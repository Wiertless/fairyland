// CPU-time timers and clocks (profilers, runtimes, test suites): ITIMER_VIRTUAL/PROF, timer_create on process and
// thread CPU clocks, another process's clock, many timers, RLIMIT_CPU / AS / DATA, rusage. Prints "cputimers ok".
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("cputimers FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)

static volatile sig_atomic_t hits[65];
static void on_sig(int s) { hits[s]++; }

static double secs(clockid_t c) {
	struct timespec t;
	CHECK(!clock_gettime(c, &t));
	return t.tv_sec + t.tv_nsec / 1e9;
}
static volatile unsigned long sink;
static void burn_until(int sig, int n) {  // burns CPU until n signals arrived, 20 s of wall clock at most
	double end = secs(CLOCK_MONOTONIC) + 20;
	while (hits[sig] < n) {
		for (int i = 0; i < 100000; i++) sink += i;
		CHECK(secs(CLOCK_MONOTONIC) < end);
	}
}
static void burn(double s) {
	double end = secs(CLOCK_THREAD_CPUTIME_ID) + s;
	while (secs(CLOCK_THREAD_CPUTIME_ID) < end) sink++;
}

static void itimers(void) {
	for (int which = ITIMER_VIRTUAL; which <= ITIMER_PROF; which++) {
		int sig = which == ITIMER_VIRTUAL ? SIGVTALRM : SIGPROF;
		struct itimerval v = {{0, 20000}, {0, 30000}}, got;
		CHECK(!setitimer(which, &v, NULL));
		CHECK(!getitimer(which, &got) && got.it_interval.tv_usec == 20000 && got.it_value.tv_usec > 0 && got.it_value.tv_usec <= 40000);
		usleep(200000);  // no CPU time, no signal
		CHECK(hits[sig] == 0);
		burn_until(sig, 3);
		memset(&v, 0, sizeof v);
		CHECK(!setitimer(which, &v, &got) && got.it_interval.tv_usec == 20000);
		hits[sig] = 0;
	}
}

static void *burner(void *x) {
	clockid_t c;
	CHECK(!pthread_getcpuclockid(pthread_self(), &c));
	burn(0.3);
	CHECK(secs(c) >= 0.29 && secs(CLOCK_THREAD_CPUTIME_ID) >= 0.29);
	while (*(volatile int *)x == 0) usleep(1000);
	return NULL;
}

static void clocks(void) {
	pthread_t th;
	int stop = 0;
	CHECK(!pthread_create(&th, NULL, burner, &stop));
	clockid_t c;
	CHECK(!pthread_getcpuclockid(th, &c));
	double end = secs(CLOCK_MONOTONIC) + 20;
	while (secs(c) < 0.29) { CHECK(secs(CLOCK_MONOTONIC) < end); usleep(10000); }
	CHECK(secs(CLOCK_THREAD_CPUTIME_ID) < secs(CLOCK_PROCESS_CPUTIME_ID));
	stop = 1;
	pthread_join(th, NULL);
	// another process's CPU clock
	int p[2];
	CHECK(!pipe(p));
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) { burn(0.3); (void)!write(p[1], "x", 1); pause(); _exit(0); }
	char b;
	CHECK(read(p[0], &b, 1) == 1);
	CHECK(!clock_getcpuclockid(k, &c));
	CHECK(secs(c) >= 0.25 && secs(c) < 20);
	CHECK(!clock_getcpuclockid(0, &c) && secs(c) > 0.2);
	CHECK(clock_getcpuclockid(0x3ffffff, &c) == ESRCH);
	kill(k, SIGKILL);
	struct rusage kids, before;
	CHECK(!getrusage(RUSAGE_CHILDREN, &before));
	CHECK(waitpid(k, NULL, 0) == k);
	CHECK(!getrusage(RUSAGE_CHILDREN, &kids));
	CHECK(kids.ru_utime.tv_sec * 1e6 + kids.ru_utime.tv_usec + kids.ru_stime.tv_sec * 1e6 + kids.ru_stime.tv_usec >= 250000);
	struct rusage t, self;
	burn(0.05);
	CHECK(!getrusage(RUSAGE_THREAD, &t) && !getrusage(RUSAGE_SELF, &self) && self.ru_maxrss > 0);
	double tu = t.ru_utime.tv_sec + t.ru_stime.tv_sec + (t.ru_utime.tv_usec + t.ru_stime.tv_usec) / 1e6;
	CHECK(tu >= 0.04 && tu <= secs(CLOCK_PROCESS_CPUTIME_ID));
}

static void posix_timers(void) {
	struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGRTMIN};
	for (int i = 0; i < 2; i++) {
		timer_t t;
		CHECK(!timer_create(i ? CLOCK_THREAD_CPUTIME_ID : CLOCK_PROCESS_CPUTIME_ID, &ev, &t));
		struct itimerspec v = {{0, 10000000}, {0, 20000000}}, got;
		CHECK(!timer_settime(t, 0, &v, NULL) && !timer_gettime(t, &got) && got.it_value.tv_nsec > 0);
		usleep(100000);
		CHECK(hits[SIGRTMIN] == 0);
		burn_until(SIGRTMIN, 3);
		CHECK(!timer_delete(t));
		hits[SIGRTMIN] = 0;
		// absolute, on the CPU clock
		CHECK(!timer_create(CLOCK_PROCESS_CPUTIME_ID, &ev, &t));
		double at = secs(CLOCK_PROCESS_CPUTIME_ID) + 0.05;
		v = (struct itimerspec){{0, 0}, {(time_t)at, (long)((at - (long)at) * 1e9)}};
		CHECK(!timer_settime(t, TIMER_ABSTIME, &v, NULL));
		burn_until(SIGRTMIN, 1);
		CHECK(secs(CLOCK_PROCESS_CPUTIME_ID) >= at - 0.001 && !timer_delete(t));
		hits[SIGRTMIN] = 0;
	}
	static timer_t many[300];
	for (int i = 0; i < 300; i++) CHECK(!timer_create(CLOCK_MONOTONIC, &ev, &many[i]));
	struct itimerspec v = {{0, 0}, {0, 10000000}};
	CHECK(!timer_settime(many[299], 0, &v, NULL));
	double end = secs(CLOCK_MONOTONIC) + 5;
	while (!hits[SIGRTMIN]) CHECK(secs(CLOCK_MONOTONIC) < end);
	for (int i = 0; i < 300; i++) CHECK(!timer_delete(many[i]));
	hits[SIGRTMIN] = 0;
	// timerfd: absolute realtime, cancel-on-set taken (the clock is not set here)
	int fd = timerfd_create(CLOCK_REALTIME, 0);
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	v = (struct itimerspec){{0, 0}, {now.tv_sec, now.tv_nsec + 1}};
	CHECK(fd >= 0 && !timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &v, NULL));
	unsigned long long n;
	CHECK(read(fd, &n, 8) == 8 && n == 1);
	v.it_value = (struct timespec){now.tv_sec + 100, 0};
	struct itimerspec left;
	CHECK(!timerfd_settime(fd, TFD_TIMER_ABSTIME, &v, NULL) && !timerfd_gettime(fd, &left));
	CHECK(left.it_value.tv_sec >= 90 && left.it_value.tv_sec <= 100);
	close(fd);
}

static void limits(void) {
	// RLIMIT_CPU: SIGXCPU at the soft limit, SIGKILL at the hard one
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		struct rlimit rl = {1, 3};
		CHECK(!setrlimit(RLIMIT_CPU, &rl));
		burn_until(SIGXCPU, 1);
		CHECK(secs(CLOCK_PROCESS_CPUTIME_ID) >= 0.9);
		for (double end = secs(CLOCK_MONOTONIC) + 30; secs(CLOCK_MONOTONIC) < end;) sink++;
		_exit(1);
	}
	int st;
	CHECK(waitpid(k, &st, 0) == k && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
	// an inherited limit
	struct rlimit cpu = {1, RLIM_INFINITY};
	k = fork();
	if (!k) {
		CHECK(!setrlimit(RLIMIT_CPU, &cpu));
		signal(SIGXCPU, SIG_DFL);
		pid_t g = fork();
		if (!g) for (double end = secs(CLOCK_MONOTONIC) + 30; secs(CLOCK_MONOTONIC) < end;) sink++;
		int s2;
		_exit(!(waitpid(g, &s2, 0) == g && WIFSIGNALED(s2) && WTERMSIG(s2) == SIGXCPU));
	}
	CHECK(waitpid(k, &st, 0) == k && st == 0);
	// RLIMIT_AS and RLIMIT_DATA
	for (int res = 0; res < 2; res++) {
		k = fork();
		CHECK(k >= 0);
		if (!k) {
			struct rlimit rl = {512 << 20, RLIM_INFINITY};
			CHECK(!setrlimit(res ? RLIMIT_DATA : RLIMIT_AS, &rl));
			void *a = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			CHECK(a != MAP_FAILED);
			CHECK(mmap(NULL, 1 << 30, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == ENOMEM);
			CHECK(mremap(a, 1 << 20, 1 << 30, MREMAP_MAYMOVE) == MAP_FAILED && errno == ENOMEM);
			errno = 0;
			void *(*volatile alloc)(size_t) = malloc;  // (clang knows malloc, and that it leaves errno alone)
			void *volatile m = alloc(1 << 30);
			CHECK(m == NULL && errno == ENOMEM);
			// reservations without write access are not data
			void *r = mmap(NULL, 1 << 30, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
			CHECK(res ? r != MAP_FAILED : r == MAP_FAILED);
			_exit(0);
		}
		CHECK(waitpid(k, &st, 0) == k && st == 0);
	}
}

int main(void) {
	alarm(120);
	signal(SIGVTALRM, on_sig);
	signal(SIGPROF, on_sig);
	signal(SIGRTMIN, on_sig);
	signal(SIGXCPU, on_sig);
	itimers();
	clocks();
	posix_timers();
	limits();
	printf("cputimers ok\n");
	return 0;
}
