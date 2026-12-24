// Micro/compute benchmark, built twice from this file: as a Linux guest (/opt/lxtest/bench, run under lxk) and
// as native iOS code in the spike app (BENCH_NATIVE, entry bench_main). Same source, same compiler (clang -O2),
// same device: the difference is what Fairyland costs. Lines: "bench <name> <value> <unit>". Arguments pick the
// groups: sys, thr, fs, ipc, mem, cmd, proc (all portable: also a native build for comparison).
// bench run NAME N CMD ARGS...: starts CMD N times (output to /dev/null) and prints the median time (test/perf).
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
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
#include <sys/wait.h>
extern char **environ;
#ifdef __linux__
#include <sys/epoll.h>
#include <sys/eventfd.h>
#else
#include <sys/event.h>
#endif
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
#if !defined(BENCH_NATIVE) && defined(__linux__)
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
#if !defined(BENCH_NATIVE) && defined(__linux__)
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
#define CROWD 200000
static pthread_mutex_t busy = PTHREAD_MUTEX_INITIALIZER;
static void *crowd(void *a) {  // everybody wants the same lock, with a little to do inside and outside
	for (int i = 0; i < CROWD; i++) {
		pthread_mutex_lock(&busy);
		sink++;
		pthread_mutex_unlock(&busy);
		for (volatile int k = 0; k < 20; k++) {}
	}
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
	pthread_t c[4];
	t = now();
	for (int i = 0; i < 4; i++) pthread_create(&c[i], NULL, crowd, NULL);
	for (int i = 0; i < 4; i++) pthread_join(c[i], NULL);
	out("mutex-4-threads", (now() - t) / (4.0 * CROWD) * 1e9, "ns");
}

#ifndef BENCH_NATIVE
// processes (guest only: iOS apps cannot spawn processes)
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
	char *argv[] = {access("/bin/true", X_OK) ? "/usr/bin/true" : "/bin/true", NULL};  // macOS: the latter
	double t = now();
	for (int i = 0; i < n; i++) {
		pid_t pid = fork();
		if (pid == 0) { execve(argv[0], argv, environ); _exit(127); }
		waitpid(pid, NULL, 0);
	}
	out("fork+exec true", (now() - t) / n * 1e3, "ms");
	t = now();
	for (int i = 0; i < n; i++) {
		pid_t pid = vfork();
		if (pid == 0) { execve(argv[0], argv, environ); _exit(127); }
		waitpid(pid, NULL, 0);
	}
	out("vfork+exec true", (now() - t) / n * 1e3, "ms");
	t = now();
	for (int i = 0; i < n; i++) {
		pid_t pid;
		if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0) waitpid(pid, NULL, 0);
	}
	out("spawn /bin/true", (now() - t) / n * 1e3, "ms");
	big = 500 << 20;
	h = malloc(big);
	memset(h, 1, big);
	sink = (uint64_t)(uintptr_t)h;
	out("fork-500M-heap", forks(3), "ms");
	free(h);
	size_t sp = 1ull << 30;  // last (freeing its images may slow what follows); a big reservation with one touched page per MiB (sparse heap, thread stacks)
	char *s = mmap(NULL, sp, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (s != MAP_FAILED) {
		for (size_t o = 0; o < sp; o += 1 << 20) s[o] = 1;
		out("fork-1G-sparse", forks(n), "ms");
		munmap(s, sp);
	}
}
#endif

#ifndef BENCH_NATIVE  // the app's native build keeps the compute lines
// ---- files (everything under FS, made on first use) ----
#define FS "/tmp/lxbench.d"
#define DEEP FS "/a/b/c/d/e/f/g/h/file"
#define T(name, n, unit, scale, ...) do { double t_ = now(); for (long i = 0; i < (n); i++) { __VA_ARGS__; } \
	out(name, (now() - t_) / (double)(n) * (scale), unit); } while (0)

static void put_file(const char *p, size_t n) {
	static char z[4096];
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return;
	while (n) { size_t k = n < sizeof z ? n : sizeof z; if (write(fd, z, k) != (ssize_t)k) break; n -= k; }
	close(fd);
}

static void fs_setup(void) {
	mkdir(FS, 0755);
	char p[256];
	snprintf(p, sizeof p, "%s", FS);
	for (const char *d = "abcdefgh"; *d; d++) {
		size_t n = strlen(p);
		snprintf(p + n, sizeof p - n, "/%c", *d);
		mkdir(p, 0755);
	}
	put_file(DEEP, 4096);
	put_file(FS "/short", 4096);
	if (access(FS "/dir/f999", F_OK)) {
		mkdir(FS "/dir", 0755);
		for (int i = 0; i < 1000; i++) { snprintf(p, sizeof p, FS "/dir/f%d", i); put_file(p, 0); }
	}
	// a source tree: 40 directories of 25 files, two levels
	if (access(FS "/tree/d4/s7/f24", F_OK)) {
		mkdir(FS "/tree", 0755);
		for (int d = 0; d < 5; d++) {
			snprintf(p, sizeof p, FS "/tree/d%d", d);
			mkdir(p, 0755);
			for (int s = 0; s < 8; s++) {
				snprintf(p, sizeof p, FS "/tree/d%d/s%d", d, s);
				mkdir(p, 0755);
				for (int f = 0; f < 25; f++) { snprintf(p, sizeof p, FS "/tree/d%d/s%d/f%d", d, s, f); put_file(p, 100); }
			}
		}
	}
}

static int walked;
static void walk(const char *dir) {  // what `git status` does: readdir, lstat of every entry
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[512];
		struct stat st;
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		if (lstat(p, &st)) continue;
		walked++;
		if (S_ISDIR(st.st_mode)) walk(p);
	}
	closedir(d);
}

static void open_close(const char *p) { int fd = open(p, O_RDONLY); if (fd >= 0) close(fd); }

static void path_lines(const char *who) {
	const long n = 20000;
	struct stat st;
	char name[40];
#define N(x) (snprintf(name, sizeof name, "%s%s", x, who), name)
	T(N("open-short"), n, "us", 1e6, open_close(FS "/short"));
	T(N("open-deep"), n, "us", 1e6, open_close(DEEP));
	T(N("stat-short"), n, "us", 1e6, sink += (uint64_t)stat(FS "/short", &st));
	T(N("stat-deep"), n, "us", 1e6, sink += (uint64_t)stat(DEEP, &st));
	T(N("stat-missing"), n, "us", 1e6, sink += (uint64_t)stat(FS "/a/b/c/nothing", &st));
	T(N("access-lib"), n, "us", 1e6, sink += (uint64_t)access("/usr/lib/os-release", R_OK));
	T(N("tree-walk-1k"), 10, "ms", 1e3, walked = 0; walk(FS "/tree"));
	if (walked != 1045) printf("bench: tree walk saw %d\n", walked);
#undef N
}

static void on_sig(int s) { sink += (uint64_t)s; }

static void b_fs(void) {
	fs_setup();
	struct stat st;
	path_lines("");
	T("fstat", 200000, "ns", 1e9, sink += (uint64_t)fstat(1, &st));
	T("readdir-1000", 100, "us", 1e6, {
		DIR *d = opendir(FS "/dir");
		if (!d) break;
		while (readdir(d)) sink++;
		closedir(d);
	});
	int fd = open(FS "/short", O_RDWR);
	static char buf[4096];
	T("pread-64B", 100000, "ns", 1e9, sink += (uint64_t)pread(fd, buf, 64, 0));
	T("pwrite-64B", 100000, "ns", 1e9, sink += (uint64_t)pwrite(fd, buf, 64, 0));
	T("pread-4K", 100000, "ns", 1e9, sink += (uint64_t)pread(fd, buf, 4096, 0));
	close(fd);
	T("create+unlink", 3000, "us", 1e6, { put_file(FS "/tmpf", 0); unlink(FS "/tmpf"); });
	T("rename", 3000, "us", 1e6, { rename(FS "/short", FS "/short2"); rename(FS "/short2", FS "/short"); });
	if (!getuid()) {  // permission checks: the same lookups as another user
		fflush(stdout);
		pid_t pid = fork();
		if (!pid) {
			if (setgid(65534) || setuid(65534)) _exit(1);
			path_lines("-user");
			fflush(stdout);
			_exit(0);
		}
		waitpid(pid, NULL, 0);
	}
}

// ---- memory, signals, sockets ----
static void b_ipc(void) {
	T("mmap-munmap-64K", 20000, "us", 1e6, {
		char *p = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) break;
		p[0] = 1;
		munmap(p, 1 << 16);
	});
	signal(SIGUSR1, on_sig);
	T("signal-raise", 50000, "us", 1e6, raise(SIGUSR1));
	T("kill-self", 50000, "us", 1e6, kill(getpid(), SIGUSR1));
	int sv[2];
	char c = 0;
	if (!socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) {
		T("socketpair-rt", 100000, "us", 1e6, if (write(sv[0], "x", 1) != 1 || read(sv[1], &c, 1) != 1) break);
		fflush(stdout);
		pid_t pid = fork();
		if (!pid) {
			close(sv[0]);
			while (read(sv[1], &c, 1) == 1 && write(sv[1], &c, 1) == 1) {}
			_exit(0);
		}
		T("socket-2proc-rt", 20000, "us", 1e6, if (write(sv[0], "x", 1) != 1 || read(sv[0], &c, 1) != 1) break);
		close(sv[1]);
		close(sv[0]);
		waitpid(pid, NULL, 0);
	}
	fflush(stdout);
	pid_t rq = fork();  // a request to the kernel server, from a process that is not the server's
	if (!rq) {
		T("getpgid-child", 20000, "us", 1e6, sink += (uint64_t)getpgid(0));
		T("kill-0-child", 20000, "us", 1e6, sink += (uint64_t)kill(getpid(), 0));
#ifdef __linux__
		int ev = eventfd(0, EFD_NONBLOCK);
		uint64_t v = 1;
		T("eventfd-rt-child", 10000, "us", 1e6, if (write(ev, &v, 8) != 8 || read(ev, &v, 8) != 8) break);
#endif
		fflush(stdout);
		_exit(0);
	}
	waitpid(rq, NULL, 0);
	struct sockaddr_un sa = {.sun_family = AF_UNIX};
	snprintf(sa.sun_path, sizeof sa.sun_path, "/tmp/lxbench.sock");
	unlink(sa.sun_path);
	int l = socket(AF_UNIX, SOCK_STREAM, 0);
	if (l >= 0 && !bind(l, (struct sockaddr *)&sa, sizeof sa) && !listen(l, 16))
		T("unix-connect", 3000, "us", 1e6, {
			int s = socket(AF_UNIX, SOCK_STREAM, 0);
			if (connect(s, (struct sockaddr *)&sa, sizeof sa)) { printf("bench: connect: %s\n", strerror(errno)); close(s); break; }
			close(accept(l, NULL, NULL));
			close(s);
		});
	close(l);
	unlink(sa.sun_path);
}

// ---- memory: page faults, mappings of files, and a stream between two processes ----
static void stream(const char *name, int rd, int wr) {  // MB/s of 64 KiB writes from a child
	static char b[65536];
	fflush(stdout);
	const long total = 512l << 20;
	double t = now();
	pid_t pid = fork();
	if (!pid) {
		close(rd);
		for (long n = 0; n < total;) { ssize_t k = write(wr, b, sizeof b); if (k <= 0) break; n += k; }
		_exit(0);
	}
	close(wr);
	long got = 0;
	for (ssize_t k; (k = read(rd, b, sizeof b)) > 0;) got += k;
	t = now() - t;
	close(rd);
	waitpid(pid, NULL, 0);
	out(name, (double)got / t / 1e6, "MB/s");
}
static void b_memory(void) {
	const size_t n = 256 << 20, pg = 16384;
	T("fault-anon", 4, "ns/page", 1e9 / (double)(n / pg), {
		char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) break;
		for (size_t o = 0; o < n; o += pg) p[o] = 1;
		munmap(p, n);
	});
	fs_setup();
	put_file(FS "/big", 32 << 20);
	int fd = open(FS "/big", O_RDONLY);
	T("mmap-file-32M", 8, "us", 1e6, {
		char *p = mmap(NULL, 32 << 20, PROT_READ, MAP_PRIVATE, fd, 0);
		if (p == MAP_FAILED) break;
		for (size_t o = 0; o < 32 << 20; o += pg) sink += (uint64_t)p[o];
		munmap(p, 32 << 20);
	});
	close(fd);
	T("mprotect-16K", 50000, "us", 1e6, { static char *p; if (!p) p = mmap(NULL, pg, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); mprotect(p, pg, i & 1 ? 3 : 1); });
	int p[2], sv[2];
	if (!pipe(p)) stream("pipe-stream", p[0], p[1]);
	if (!socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) stream("socket-stream", sv[0], sv[1]);
	// an event loop with many fds, of which a few are ready each time (native macOS: its kqueue)
	enum { NP = 200, HOT = 8 };
	static int ps[NP][2];
	int made = 0;
	while (made < NP && !pipe(ps[made])) made++;
#ifdef __linux__
	int ep = epoll_create1(0);
	for (int i = 0; i < made; i++) { struct epoll_event e = {.events = EPOLLIN, .data.u32 = (uint32_t)i}; epoll_ctl(ep, EPOLL_CTL_ADD, ps[i][0], &e); }
	struct epoll_event ev[64];
#else
	int ep = kqueue();
	for (int i = 0; i < made; i++) { struct kevent e; EV_SET(&e, ps[i][0], EVFILT_READ, EV_ADD, 0, 0, (void *)(intptr_t)i); kevent(ep, &e, 1, NULL, 0, NULL); }
	struct kevent ev[64];
#endif
	T("event-loop-200", 20000, "us", 1e6, {
		char c = 0;
		for (int k = 0; k < HOT; k++) if (write(ps[(i * 7 + k * 25) % made][1], &c, 1) != 1) break;
		for (int left = HOT; left > 0;) {
#ifdef __linux__
			int r = epoll_wait(ep, ev, 64, -1);
			for (int k = 0; k < r; k++) sink += (uint64_t)read(ps[ev[k].data.u32][0], &c, 1);
#else
			int r = kevent(ep, NULL, 0, ev, 64, NULL);
			for (int k = 0; k < r; k++) sink += (uint64_t)read((int)ev[k].ident, &c, 1);
#endif
			left -= r;
		}
	});
	close(ep);
	while (made--) close(ps[made][0]), close(ps[made][1]);
}

// ---- whole commands ----
static double run(char *const argv[], int n) {  // ms each
	double t = now();
	for (int i = 0; i < n; i++) {
		pid_t pid;
		int ws = 0;
		if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) || waitpid(pid, &ws, 0) != pid || ws)
			return -1;
	}
	return (now() - t) / n * 1e3;
}
static void b_cmd(void) {
	char *loop[] = {"/bin/sh", "-c", "i=0; while [ $i -lt 200 ]; do /bin/true; i=$((i+1)); done", NULL};
	out("shell-200-cmds", run(loop, 1), "ms");
	char *pipes[] = {"/bin/sh", "-c", "i=0; while [ $i -lt 20 ]; do ls /etc | wc -l >/dev/null; i=$((i+1)); done", NULL};
	out("shell-20-pipes", run(pipes, 1), "ms");
	char *sub[] = {"/bin/sh", "-c", "i=0; while [ $i -lt 40 ]; do x=$(echo $i); i=$((i+1)); done", NULL};
	out("shell-40-subsh", run(sub, 1), "ms");
	if (!access("/usr/bin/python3", X_OK)) {
		char *py[] = {"/usr/bin/python3", "-c", "pass", NULL};
		out("python-pass", run(py, 10), "ms");
		char *imp[] = {"/usr/bin/python3", "-c", "import json, subprocess, asyncio", NULL};
		out("python-import", run(imp, 5), "ms");
	}
	if (!access("/usr/bin/git", X_OK)) {
		fs_setup();
		char *init[] = {"/bin/sh", "-c", "cd " FS "/tree && { [ -d .git ] || { git init -q && git add -A && git -c user.name=b -c user.email=b@b commit -qm x; }; }", NULL};
		run(init, 1);
		char *st[] = {"/bin/sh", "-c", "cd " FS "/tree && exec git status --porcelain", NULL};
		out("git-status-1k", run(st, 10), "ms");
	}
}
#endif

static const char *only;  // the groups asked for, NULL: all
static int want(const char *g) { return !only || strstr(only, g); }
int bench_main(void (*e)(const char *)) {
	emit = e;
	if (!only) {
		b_int();
		b_fp();
		b_mem();
		b_sort();
	}
	if (want("sys")) b_sys();
	if (want("thr")) b_thr();
#ifndef BENCH_NATIVE
	if (want("fs")) b_fs();
	if (want("ipc")) b_ipc();
	if (want("mem")) b_memory();
	if (want("cmd")) b_cmd();
	if (want("proc")) b_proc();
#endif
	return 0;
}

#ifndef BENCH_NATIVE
static void put(const char *s) { puts(s); fflush(stdout); }
static int by_value(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static int run_cmd(const char *name, int n, char **av) {
	double v[1000];
	if (n < 1 || n > 1000) return 2;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	for (int i = 0; i < n; i++) {
		pid_t pid;
		int ws = 0;
		double t = now();
		int e = posix_spawnp(&pid, av[0], &fa, NULL, av, environ);
		if (e || waitpid(pid, &ws, 0) != pid || ws) { fprintf(stderr, "bench: %s: %s, status %#x\n", name, e ? strerror(e) : av[0], ws); return 1; }
		v[i] = (now() - t) * 1e3;
	}
	qsort(v, (size_t)n, sizeof *v, by_value);
	out(name, v[n / 2], "ms");
	return 0;
}
int main(int argc, char **argv) {
	static char groups[128];
	if (argc > 4 && !strcmp(argv[1], "run")) { emit = put; return run_cmd(argv[2], atoi(argv[3]), argv + 4); }
	for (int i = 1; i < argc; i++) {
		strncat(groups, argv[i], sizeof groups - strlen(groups) - 2);
		strcat(groups, " ");
		only = groups;
	}
	return bench_main(put);
}
#endif
