// CPU time accounting: times(), getrusage(SELF/CHILDREN), CLOCK_PROCESS/THREAD_CPUTIME_ID all advance while the
// process burns CPU (openssl speed divides by times() user time), and a reaped child's time shows up in the
// children totals. Prints "cputime ok".
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c, ...) do { if (!(c)) { printf("cputime FAIL: " __VA_ARGS__); printf("\n"); fflush(stdout); exit(1); } } while (0)

static double ts(clockid_t c) {
	struct timespec t;
	clock_gettime(c, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}
static double tv(struct timeval t) { return t.tv_sec + t.tv_usec / 1e6; }
static double ru(int who) {
	struct rusage r;
	CHECK(getrusage(who, &r) == 0, "getrusage(%d)", who);
	return tv(r.ru_utime) + tv(r.ru_stime);
}

static volatile unsigned long sink;
static void burn(double s) {
	double end = ts(CLOCK_MONOTONIC) + s;
	while (ts(CLOCK_MONOTONIC) < end) for (int i = 0; i < 100000; i++) sink += (unsigned long)i * i;
}

int main(void) {
	long hz = sysconf(_SC_CLK_TCK);
	CHECK(hz == 100, "_SC_CLK_TCK %ld", hz);
	struct tms t0, t1;
	clock_t e0 = times(&t0);
	CHECK(e0 != (clock_t)-1, "times");
	double p0 = ts(CLOCK_PROCESS_CPUTIME_ID), th0 = ts(CLOCK_THREAD_CPUTIME_ID), r0 = ru(RUSAGE_SELF);
	burn(0.3);
	clock_t e1 = times(&t1);
	double p = ts(CLOCK_PROCESS_CPUTIME_ID) - p0, th = ts(CLOCK_THREAD_CPUTIME_ID) - th0, r = ru(RUSAGE_SELF) - r0;
	double u = (double)(t1.tms_utime - t0.tms_utime + t1.tms_stime - t0.tms_stime) / hz;
	double e = (double)(e1 - e0) / hz;
	// a loaded machine may not give us the whole 0.3 s; 0.1 s of CPU still tells "advances" from "stuck at 0"
	CHECK(e >= 0.25 && e < 5, "times() elapsed %.2f s", e);
	CHECK(u >= 0.1 && u < 1, "times() user+sys %.2f s", u);
	CHECK(p >= 0.1 && p < 1, "CLOCK_PROCESS_CPUTIME_ID %.3f s", p);
	CHECK(th >= 0.1 && th < 1, "CLOCK_THREAD_CPUTIME_ID %.3f s", th);
	CHECK(r >= 0.1 && r < 1, "getrusage(SELF) %.3f s", r);
	CHECK(p - r < 0.05 && r - p < 0.05, "process clock %.3f vs rusage %.3f", p, r);
	double c0 = ru(RUSAGE_CHILDREN);  // not always 0: Linux keeps it across execve (sh -c 'a; exec b')
	clock_t k0 = t1.tms_cutime + t1.tms_cstime;

	pid_t pid = fork();
	CHECK(pid >= 0, "fork");
	if (!pid) { burn(0.3); _exit(0); }
	int st;
	struct rusage cr;
	CHECK(wait4(pid, &st, 0, &cr) == pid && WIFEXITED(st), "wait4");
	double w = tv(cr.ru_utime) + tv(cr.ru_stime), c = ru(RUSAGE_CHILDREN) - c0;
	times(&t1);
	CHECK(w >= 0.1 && w < 1, "wait4 rusage %.3f s", w);
	CHECK(c >= 0.1 && c < 1, "getrusage(CHILDREN) %.3f s", c);
	CHECK(t1.tms_cutime + t1.tms_cstime - k0 >= 10, "tms_cutime %ld", (long)t1.tms_cutime);
	puts("cputime ok");
	return 0;
}
