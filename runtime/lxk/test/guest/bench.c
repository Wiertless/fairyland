// Micro/compute benchmark, built twice from this file: as a Linux guest (/opt/lxtest/bench, run under lxk) and
// as native iOS code in the spike app (BENCH_NATIVE, entry bench_main). Same source, same compiler (clang -O2),
// same device: the difference is what Fairyland costs. Lines: "bench <name> <value> <unit>".
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifndef BENCH_NATIVE
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
extern char **environ;
#endif

static void (*emit)(const char *);
static void out(const char *name, double v, const char *unit) {
	char b[128];
	snprintf(b, sizeof b, "bench %-14s %10.2f %s", name, v, unit);
	emit(b);
}
static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static volatile uint64_t sink;

// integer ALU: xorshift + multiply mixing, dependent chain
static void b_int(void) {
	uint64_t x = 88172645463325252ull, h = 0;
	const long n = 400000000;
	double t = now();
	for (long i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; h = (h ^ x) * 0x9E3779B97F4A7C15ull; }
	t = now() - t;
	sink = h;
	out("int-mix", n / t / 1e6, "Mops/s");
}

// floating point: 384x384 double matrix multiply (vectorized by the compiler)
static void b_fp(void) {
	enum { N = 384 };
	double *a = malloc(sizeof(double) * N * N), *b = malloc(sizeof(double) * N * N), *c = calloc(N * N, sizeof(double));
	for (int i = 0; i < N * N; i++) { a[i] = (i % 7) * 0.5; b[i] = (i % 5) * 0.25; }
	double t = now();
	for (int r = 0; r < 3; r++)
		for (int i = 0; i < N; i++)
			for (int k = 0; k < N; k++) {
				double v = a[i * N + k];
				for (int j = 0; j < N; j++) c[i * N + j] += v * b[k * N + j];
			}
	t = now() - t;
	sink = (uint64_t)c[N + 1];
	out("fp-matmul", 3.0 * 2 * N * N * N / t / 1e9, "GFLOP/s");
	free(a); free(b); free(c);
}

// memory: copy bandwidth (32 MiB buffers) and dependent random loads (64 MiB, past the caches)
static void b_mem(void) {
	size_t n = 32 << 20;
	char *s = malloc(n), *d = malloc(n);
	memset(s, 1, n); memset(d, 2, n);
	void *(*volatile cp)(void *, const void *, size_t) = memcpy;  // opaque: the copies cannot be elided
	double t = now();
	for (int r = 0; r < 20; r++) { cp(d, s, n); s[r] = (char)r; }
	t = now() - t;
	sink = (uint64_t)d[12345];
	out("memcpy", 20.0 * n / t / 1e9, "GB/s");
	free(s); free(d);
	size_t m = (64 << 20) / sizeof(uint32_t);
	uint32_t *p = malloc(m * sizeof *p);
	for (size_t i = 0; i < m; i++) p[i] = (uint32_t)i;
	uint64_t x = 1;
	for (size_t i = m - 1; i > 0; i--) {  // one random cycle (Sattolo)
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		size_t j = x % i;
		uint32_t tmp = p[i]; p[i] = p[j]; p[j] = tmp;
	}
	uint32_t k = 0;
	const long steps = 20000000;
	t = now();
	for (long i = 0; i < steps; i++) k = p[k];
	t = now() - t;
	sink = k;
	out("mem-latency", t / steps * 1e9, "ns/load");
	free(p);
}

// branchy integer work: quicksort of 4M ints
static void qs(int *a, long lo, long hi) {
	while (lo < hi) {
		int p = a[(lo + hi) / 2];
		long i = lo, j = hi;
		while (i <= j) {
			while (a[i] < p) i++;
			while (a[j] > p) j--;
			if (i <= j) { int t = a[i]; a[i++] = a[j]; a[j--] = t; }
		}
		if (j - lo < hi - i) { qs(a, lo, j); lo = i; } else { qs(a, i, hi); hi = j; }
	}
}
static void b_sort(void) {
	long n = 4 << 20;
	int *a = malloc(sizeof(int) * (size_t)n);
	uint64_t x = 7;
	for (long i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; a[i] = (int)x; }
	double t = now();
	qs(a, 0, n - 1);
	t = now() - t;
	sink = (uint64_t)a[n / 2];
	out("quicksort-4M", t * 1e3, "ms");
	free(a);
}

// syscalls
static void b_sys(void) {
	const long n = 1000000;
	double t = now();
	for (long i = 0; i < n; i++) sink += (uint64_t)getppid();  // a real syscall on both (musl and Darwin don't cache it)
	t = now() - t;
	out("syscall-getppid", t / n * 1e9, "ns");
	t = now();
	for (long i = 0; i < n; i++) sink += (uint64_t)getpid();
	t = now() - t;
	out("getpid", t / n * 1e9, "ns");
	struct timespec ts;
	t = now();
	for (long i = 0; i < n; i++) { clock_gettime(CLOCK_MONOTONIC, &ts); sink += (uint64_t)ts.tv_nsec; }
	t = now() - t;
	out("clock_gettime", t / n * 1e9, "ns");
	t = now();
	for (long i = 0; i < n; i++) { clock_gettime(CLOCK_REALTIME, &ts); sink += (uint64_t)ts.tv_nsec; }
	t = now() - t;
	out("clock_realtime", t / n * 1e9, "ns");
	struct timeval tv;
	t = now();
	for (long i = 0; i < n; i++) { gettimeofday(&tv, NULL); sink += (uint64_t)tv.tv_usec; }
	t = now() - t;
	out("gettimeofday", t / n * 1e9, "ns");
	t = now();
	for (long i = 0; i < n; i++) { clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts); sink += (uint64_t)ts.tv_nsec; }
	t = now() - t;
	out("clock_cputime", t / n * 1e9, "ns");
	t = now();
	for (long i = 0; i < n; i++) sched_yield();
	t = now() - t;
	out("sched_yield", t / n * 1e9, "ns");
#ifndef BENCH_NATIVE
	static int fw;
	t = now();
	for (long i = 0; i < n; i++) sink += (uint64_t)syscall(SYS_futex, &fw, 1 | 128, 1);  // FUTEX_WAKE_PRIVATE, no waiters
	t = now() - t;
	out("futex-wake-0", t / n * 1e9, "ns");
#endif
	int fd = open("/dev/null", O_WRONLY);
	const long m0 = 300000;
	t = now();
	for (long i = 0; i < m0; i++) sink += (uint64_t)write(fd, "x", 1);
	t = now() - t;
	close(fd);
	out("write-null-1B", t / m0 * 1e9, "ns");
	fd = open("/dev/zero", O_RDONLY);
	char c;
	const long m = 300000;
	t = now();
	for (long i = 0; i < m; i++) sink += (uint64_t)read(fd, &c, 1);
	t = now() - t;
	close(fd);
	out("read-1B", t / m * 1e9, "ns");
	int p[2];
	if (pipe(p)) return;
	t = now();
	for (long i = 0; i < m; i++) { if (write(p[1], "x", 1) != 1 || read(p[0], &c, 1) != 1) break; }
	t = now() - t;
	close(p[0]); close(p[1]);
	out("pipe-1B-rt", t / m * 1e9, "ns");
#ifndef BENCH_NATIVE
	int e = eventfd(0, EFD_NONBLOCK);  // event loops (glib, libuv) wake themselves with one per posted callback
	const long me = 20000;
	uint64_t v = 1;
	t = now();
	for (long i = 0; i < me; i++) if (write(e, &v, 8) != 8 || read(e, &v, 8) != 8) { puts("bench: eventfd failed"); break; }
	t = now() - t;
	close(e);
	out("eventfd-rt", t / me * 1e9, "ns");
#endif
}

// threads: create+join, and a mutex/condvar ping-pong (futex wake + context switch each way)
static void *noop(void *a) { return a; }
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int turn, rounds_left;
static void *pong(void *a) {
	pthread_mutex_lock(&mu);
	while (rounds_left > 0) {
		while (turn != 1 && rounds_left > 0) pthread_cond_wait(&cv, &mu);
		turn = 0;
		pthread_cond_signal(&cv);
	}
	pthread_mutex_unlock(&mu);
	return a;
}
static void b_thr(void) {
	const int n = 2000;
	double t = now();
	for (int i = 0; i < n; i++) { pthread_t th; pthread_create(&th, NULL, noop, NULL); pthread_join(th, NULL); }
	t = now() - t;
	out("thread-create", t / n * 1e6, "us");
	const int r = 50000;
	rounds_left = r;
	turn = 0;
	pthread_t th;
	pthread_create(&th, NULL, pong, NULL);
	t = now();
	pthread_mutex_lock(&mu);
	for (int i = 0; i < r; i++) {
		turn = 1;
		pthread_cond_signal(&cv);
		while (turn != 0) pthread_cond_wait(&cv, &mu);
	}
	rounds_left = 0;
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mu);
	t = now() - t;
	pthread_join(th, NULL);
	out("thread-pingpong", t / r * 1e6, "us/rt");
}

#ifndef BENCH_NATIVE
// processes (guest only: iOS apps cannot spawn processes)
#include <sys/mman.h>
static double forks(int n) {  // fork + _exit + wait, ms each
	double t = now();
	for (int i = 0; i < n; i++) {
		pid_t pid = fork();
		if (pid == 0) _exit(0);
		waitpid(pid, NULL, 0);
	}
	return (now() - t) / n * 1e3;
}
static void b_proc(void) {
	const int n = 10;
	out("fork+exit+wait", forks(n), "ms");
	size_t big = 64 << 20;
	char *h = malloc(big);
	memset(h, 1, big);
	sink = (uint64_t)(uintptr_t)h;  // escapes: malloc + memset + free would otherwise be optimized away
	out("fork-64M-heap", forks(n), "ms");
	free(h);
	char *argv[] = {"/bin/true", NULL};
	double t = now();
	for (int i = 0; i < n; i++) {
		pid_t pid = fork();
		if (pid == 0) { execve("/bin/true", argv, environ); _exit(127); }
		waitpid(pid, NULL, 0);
	}
	out("fork+exec true", (now() - t) / n * 1e3, "ms");
	t = now();
	for (int i = 0; i < n; i++) {
		pid_t pid = vfork();
		if (pid == 0) { execve("/bin/true", argv, environ); _exit(127); }
		waitpid(pid, NULL, 0);
	}
	out("vfork+exec true", (now() - t) / n * 1e3, "ms");
	t = now();
	for (int i = 0; i < n; i++) {
		pid_t pid;
		if (posix_spawn(&pid, "/bin/true", NULL, NULL, argv, environ) == 0) waitpid(pid, NULL, 0);
	}
	out("spawn /bin/true", (now() - t) / n * 1e3, "ms");
	size_t sp = 1ull << 30;  // last (freeing its images may slow what follows); a big reservation with one touched page per MiB (sparse heap, thread stacks)
	char *s = mmap(NULL, sp, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (s != MAP_FAILED) {
		for (size_t o = 0; o < sp; o += 1 << 20) s[o] = 1;
		out("fork-1G-sparse", forks(n), "ms");
		munmap(s, sp);
	}
}
#endif

static int sys_only, proc_only;  // `bench sys` / `bench proc`: syscall / process lines only (CI)
int bench_main(void (*e)(const char *)) {
	emit = e;
	if (sys_only) { b_sys(); return 0; }
#ifndef BENCH_NATIVE
	if (proc_only) { b_proc(); return 0; }
#endif
	b_int();
	b_fp();
	b_mem();
	b_sort();
	b_sys();
	b_thr();
#ifndef BENCH_NATIVE
	b_proc();
#endif
	return 0;
}

#ifndef BENCH_NATIVE
static void put(const char *s) { puts(s); fflush(stdout); }
int main(int argc, char **argv) {
	sys_only = argc > 1 && !strcmp(argv[1], "sys");
	proc_only = argc > 1 && !strcmp(argv[1], "proc");
	return bench_main(put);
}
#endif
