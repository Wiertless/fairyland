// Job control: stop/continue (all threads, /proc T, wait WUNTRACED/WCONTINUED, SIGCHLD), SIGTTIN/SIGTTOU/^Z on a
// pty, orphaned process groups. Pure Linux. Prints "jobctl ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#define FUTEX_WAIT 0  // linux/futex.h is not in musl's headers
#define FUTEX_WAIT_PRIVATE 128

#define CHECK(c) do { if (!(c)) { char m_[256]; int n_ = snprintf(m_, sizeof m_, "jobctl: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); \
	(void)!write(report, m_, (size_t)n_); _exit(1); } } while (0)
#define WAIT_FOR(c) do { int i_ = 0; while (!(c) && i_++ < 500) msleep(10); CHECK(c); } while (0)

static int report = 1;  // the test's stdout, also in processes whose fds 0-2 are a pty

static void msleep(int ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	while (nanosleep(&ts, &ts) && errno == EINTR) {}
}

static pid_t waitt(pid_t p, int *ws, int opt) {  // -2 if nothing came within 5 s
	for (int i = 0; i < 500; i++) {
		pid_t r = waitpid(p, ws, opt | WNOHANG);
		if (r) return r;
		msleep(10);
	}
	return -2;
}

static int get(int fd) {
	struct pollfd p = {.fd = fd, .events = POLLIN};
	int v = -1;
	int n;
	while ((n = poll(&p, 1, 5000)) < 0 && errno == EINTR) {}
	CHECK(n == 1 && read(fd, &v, sizeof v) == sizeof v);
	return v;
}
static void put(int fd, int v) { CHECK(write(fd, &v, sizeof v) == sizeof v); }

static char state(pid_t p) {
	char path[64], line[256], s = 0;
	snprintf(path, sizeof path, "/proc/%d/status", (int)p);
	FILE *f = fopen(path, "r");
	if (!f) return 0;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, "State:", 6)) { s = line[6 + strspn(line + 6, " \t")]; break; }
	fclose(f);
	return s;
}

static void must_stop(pid_t p, int sig) {
	int ws = 0;
	CHECK(waitt(p, &ws, WUNTRACED) == p);
	CHECK(WIFSTOPPED(ws) && WSTOPSIG(ws) == sig && ws == (sig << 8 | 0x7f));
}
static void must_continue(pid_t p) {
	int ws = 0;
	CHECK(waitt(p, &ws, WCONTINUED) == p);
	CHECK(WIFCONTINUED(ws) && ws == 0xffff);
}
static void must_exit(pid_t p, int code) {
	int ws = 0;
	CHECK(waitt(p, &ws, 0) == p);
	CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == code);
}
static void must_die(pid_t p, int sig) {
	int ws = 0;
	CHECK(waitt(p, &ws, 0) == p);
	CHECK(WIFSIGNALED(ws) && WTERMSIG(ws) == sig);
}

static volatile sig_atomic_t chlds, chld_code, chld_status, chld_pid, conts, hups, usr1s;
static void on_chld(int s, siginfo_t *si, void *u) {
	(void)s; (void)u;
	chlds++; chld_code = si->si_code; chld_status = si->si_status; chld_pid = si->si_pid;
}
static void on_sig(int s) { if (s == SIGCONT) conts++; else if (s == SIGHUP) hups++; else usr1s++; }
static void handle(int sig, void (*f)(int), int flags) {
	struct sigaction sa = {.sa_handler = f, .sa_flags = flags};
	CHECK(!sigaction(sig, &sa, NULL));
}
static void handle_chld(int flags) {
	struct sigaction sa = {.sa_sigaction = on_chld, .sa_flags = SA_SIGINFO | SA_RESTART | flags};
	CHECK(!sigaction(SIGCHLD, &sa, NULL));
}

static pid_t job(void) {  // fork into an own process group (both sides, as shells do)
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) { alarm(30); setpgid(0, 0); return 0; }  // a failed test leaves no job behind
	setpgid(p, p);
	return p;
}

struct shared { _Atomic unsigned long tick[2]; };

static void *spin(void *p) {
	struct shared *s = p;
	for (;;) { atomic_fetch_add(&s->tick[1], 1); msleep(1); }
	return NULL;
}

static void test_stop(void) {
	struct shared *s = mmap(NULL, sizeof *s, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(s != MAP_FAILED);
	int ready[2], cmd[2];
	CHECK(!pipe(ready) && !pipe(cmd));
	handle_chld(0);
	pid_t c = job();
	if (!c) {
		signal(SIGCHLD, SIG_DFL);
		pthread_t th;
		handle(SIGCONT, on_sig, SA_RESTART);
		CHECK(!pthread_create(&th, NULL, spin, s));
		put(ready[1], 0);
		int v = get(cmd[0]);
		_exit(v == 42 && conts >= 1 ? 3 : 4);
	}
	get(ready[0]);
	static const int stops[] = {SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU};
	for (int i = 0; i < 4; i++) {
		chlds = 0;
		CHECK(!kill(c, stops[i]));
		must_stop(c, stops[i]);
		WAIT_FOR(chlds && chld_code == CLD_STOPPED);
		CHECK(chld_status == stops[i] && chld_pid == c);
		CHECK(state(c) == 'T');
		int ws;
		CHECK(waitpid(c, &ws, WNOHANG | WUNTRACED) == 0);  // reported once
		chlds = 0;
		CHECK(!kill(c, SIGCONT));
		must_continue(c);
		WAIT_FOR(chlds && chld_code == CLD_CONTINUED);
		CHECK(chld_status == SIGCONT);
		CHECK(waitpid(c, &ws, WNOHANG | WCONTINUED) == 0);
		WAIT_FOR(state(c) != 'T');
	}
	// waitid, WNOWAIT leaves the report
	CHECK(!kill(c, SIGSTOP));
	siginfo_t si = {0};
	CHECK(!waitid(P_PID, (id_t)c, &si, WSTOPPED | WNOWAIT) && si.si_pid == c && si.si_code == CLD_STOPPED && si.si_status == SIGSTOP);
	CHECK(!waitid(P_PID, (id_t)c, &si, WSTOPPED) && si.si_pid == c);
	// every thread is stopped
	msleep(100);
	unsigned long t0 = atomic_load(&s->tick[1]);
	msleep(200);
	CHECK(atomic_load(&s->tick[1]) == t0);
	// a signal to a stopped process waits for SIGCONT
	CHECK(!kill(c, SIGUSR2));
	msleep(100);
	CHECK(state(c) == 'T');
	CHECK(!kill(c, 0));
	CHECK(!kill(c, SIGKILL));  // works while stopped
	must_die(c, SIGKILL);
	// SA_NOCLDSTOP: no SIGCHLD for stop/continue, wait still reports
	handle_chld(SA_NOCLDSTOP);
	c = job();
	if (!c) { signal(SIGCHLD, SIG_DFL); put(ready[1], 0); get(cmd[0]); _exit(0); }
	get(ready[0]);
	chlds = 0;
	CHECK(!kill(c, SIGSTOP));
	must_stop(c, SIGSTOP);
	CHECK(!kill(c, SIGCONT));
	must_continue(c);
	msleep(50);
	CHECK(chlds == 0);
	put(cmd[1], 0);
	must_exit(c, 0);
	signal(SIGCHLD, SIG_DFL);
	// the read in the child is restarted after stop/continue; a handled stop signal does not stop
	c = job();
	if (!c) {
		handle(SIGTSTP, on_sig, SA_RESTART);
		put(ready[1], 0);
		int v = get(cmd[0]);  // read restarted
		_exit(v == 5 && usr1s == 1 ? 0 : 1);
	}
	get(ready[0]);
	CHECK(!kill(c, SIGTSTP));
	msleep(100);
	CHECK(state(c) != 'T');
	CHECK(!kill(c, SIGSTOP));
	must_stop(c, SIGSTOP);
	CHECK(!kill(c, SIGCONT));
	msleep(50);
	put(cmd[1], 5);
	must_exit(c, 0);
	// raise() stops and returns after the continue
	c = job();
	if (!c) { raise(SIGSTOP); _exit(6); }
	must_stop(c, SIGSTOP);
	CHECK(!kill(c, SIGCONT));
	must_exit(c, 6);
	close(ready[0]); close(ready[1]); close(cmd[0]); close(cmd[1]);
}

// Many stops and continues of a process whose threads run guest code, block in a read and sleep: no wakeup is lost,
// a stopped process uses no CPU, and another thread's execve or exit_group right after a continue gets through.
static void *sleeper(void *p) {
	(void)p;
	for (;;) msleep(2);
	return NULL;
}
static void *spinner(void *p) {
	for (;;) atomic_fetch_add(&((struct shared *)p)->tick[0], 1);
	return NULL;
}
static void *reader_thread(void *p) {
	char b;
	(void)!read((int)(long)p, &b, 1);
	return NULL;
}
static void *ender(void *p) {
	char b;
	while (read((int)(long)p, &b, 1) != 1) {}
	if (b == 'x') execl("/proc/self/exe", "jobctl", "exit", (char *)NULL);
	_exit(9);
}

static long cpu_ticks(pid_t p) {
	char path[64], b[1024];
	snprintf(path, sizeof path, "/proc/%d/stat", (int)p);
	int fd = open(path, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = 0;
	unsigned long u = 0, s = 0;
	char *q = strrchr(b, ')');
	return q && sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &u, &s) == 2 ? (long)(u + s) : -1;
}

static void test_stop_stress(void) {
	struct shared *s = mmap(NULL, sizeof *s, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(s != MAP_FAILED);
	for (int end = 0; end < 2; end++) {
		int ready[2], block[2], how[2];
		CHECK(!pipe(ready) && !pipe(block) && !pipe(how));
		pid_t c = job();
		if (!c) {
			pthread_t th[4];
			CHECK(!pthread_create(&th[0], NULL, spinner, s) && !pthread_create(&th[1], NULL, sleeper, NULL));
			CHECK(!pthread_create(&th[2], NULL, reader_thread, (void *)(long)block[0]));
			CHECK(!pthread_create(&th[3], NULL, ender, (void *)(long)how[0]));
			put(ready[1], 0);
			for (;;) pause();
		}
		get(ready[0]);
		for (int i = 0; i < 100; i++) {
			CHECK(!kill(c, SIGSTOP));
			if (i % 3) must_stop(c, SIGSTOP);  // else: continued at once, maybe before every thread parked
			CHECK(!kill(c, SIGCONT));
			if (i % 10 == 0) {
				unsigned long t0 = atomic_load(&s->tick[0]);
				WAIT_FOR(atomic_load(&s->tick[0]) != t0);
			}
		}
		CHECK(!kill(c, SIGSTOP));
		int ws = 0;
		while (waitpid(c, &ws, WNOHANG | WCONTINUED) == c) {}
		WAIT_FOR(state(c) == 'T');
		msleep(100);
		unsigned long t0 = atomic_load(&s->tick[0]);
		long cpu = cpu_ticks(c);
		msleep(500);
		CHECK(atomic_load(&s->tick[0]) == t0);
		CHECK(cpu_ticks(c) - cpu <= 2);
		// the thread that ends the process runs again only after the continue
		CHECK(write(how[1], end ? "q" : "x", 1) == 1);
		msleep(50);
		CHECK(state(c) == 'T');
		CHECK(!kill(c, SIGCONT));
		while ((ws = 0, waitt(c, &ws, 0) == c) && !WIFEXITED(ws) && !WIFSIGNALED(ws)) {}
		CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == (end ? 9 : 7));
		close(ready[0]); close(ready[1]); close(block[0]); close(block[1]); close(how[0]); close(how[1]);
	}
	munmap(s, sizeof *s);
}

// Relative timeouts across a stop (at 200 ms, continued at 800 ms). ppoll and pselect6 write the time left into the
// guest's timespec, so their restart waits that long again; sleeps and futex waits keep their deadline.
static long ms_since(const struct timespec *a) {
	struct timespec b;
	clock_gettime(CLOCK_MONOTONIC, &b);
	return (b.tv_sec - a->tv_sec) * 1000 + (b.tv_nsec - a->tv_nsec) / 1000000;
}
static long ts_ms(const struct timespec *t) { return t->tv_sec * 1000 + t->tv_nsec / 1000000; }

static int timed_call(int what) {  // 0 if it behaved
	static uint32_t word;
	struct timespec ts = {1, 0}, rem = {0, 0}, t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	long r = -1;
	switch (what) {
	case 0: r = syscall(SYS_ppoll, NULL, 0, &ts, NULL, 8); break;
	case 1: r = syscall(SYS_pselect6, 0, NULL, NULL, NULL, &ts, NULL); break;
	case 2: r = syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &ts, NULL, 0); break;
	case 3: r = syscall(SYS_futex, &word, FUTEX_WAIT, 0, &ts, NULL, 0); break;
	case 4: r = syscall(SYS_nanosleep, &ts, NULL); break;
	case 5: r = syscall(SYS_nanosleep, &ts, &rem); break;
	case 6: r = syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &ts, NULL); break;
	}
	long ms = ms_since(&t0);
	int ok = what < 2 ? r == 0 && ms >= 1450 && ms < 2100 && !ts.tv_sec && !ts.tv_nsec
	       : what < 4 ? r == -1 && errno == ETIMEDOUT && ms >= 950 && ms < 1400 && ts.tv_sec == 1 && !ts.tv_nsec
	                  : r == 0 && ms >= 950 && ms < 1400 && ts.tv_sec == 1;
	if (!ok) dprintf(report, "jobctl: timeout case %d: r %ld errno %d after %ld ms, ts %ld ms\n", what, r, errno, ms, ts_ms(&ts));
	return !ok;
}

static void test_timeouts(void) {
	enum { N = 7 };
	pid_t c[N];
	int ready[2];
	CHECK(!pipe(ready));
	for (int i = 0; i < N; i++) {
		c[i] = job();
		if (!c[i]) { put(ready[1], 0); _exit(timed_call(i)); }
	}
	for (int i = 0; i < N; i++) get(ready[0]);
	msleep(200);
	for (int i = 0; i < N; i++) CHECK(!kill(c[i], SIGSTOP));
	msleep(600);
	for (int i = 0; i < N; i++) CHECK(!kill(c[i], SIGCONT));
	for (int i = 0; i < N; i++) must_exit(c[i], 0);
	close(ready[0]); close(ready[1]);
	// the time left is written back however the call ends; a zero timeout is left alone
	int p[2];
	CHECK(!pipe(p) && write(p[1], "x", 1) == 1);
	struct pollfd pf = {.fd = p[0], .events = POLLIN};
	struct timespec ts = {5, 0};
	CHECK(syscall(SYS_ppoll, &pf, 1, &ts, NULL, 8) == 1 && ts_ms(&ts) > 4000 && ts_ms(&ts) < 5000);
	ts = (struct timespec){0, 0};
	CHECK(syscall(SYS_ppoll, &pf, 1, &ts, NULL, 8) == 1 && !ts.tv_sec && !ts.tv_nsec);
	ts = (struct timespec){-1, 0};
	CHECK(syscall(SYS_ppoll, &pf, 1, &ts, NULL, 8) == -1 && errno == EINVAL);
	CHECK(syscall(SYS_pselect6, 0, NULL, NULL, NULL, &ts, NULL) == -1 && errno == EINVAL);
	// a handler: EINTR, with the time left
	pid_t h = job();
	if (!h) {
		handle(SIGUSR1, on_sig, SA_RESTART);
		struct timespec t = {5, 0};
		struct timespec a = {0, 100000000};
		pid_t me = getpid();
		if (!fork()) { nanosleep(&a, NULL); kill(me, SIGUSR1); _exit(0); }
		long r = syscall(SYS_ppoll, NULL, 0, &t, NULL, 8);
		_exit(r == -1 && errno == EINTR && ts_ms(&t) > 4000 && ts_ms(&t) < 4950 ? 0 : 1);
	}
	must_exit(h, 0);
	close(p[0]); close(p[1]);
}

// A session on a new pty: the leader is the shell, its children the jobs.
static int master;
static struct termios tio;

static void drain(void) {
	char b[256];
	while (read(master, b, sizeof b) > 0) {}
}

static void set_tostop(int on) {
	CHECK(!tcgetattr(0, &tio));
	if (on) tio.c_lflag |= TOSTOP;
	else tio.c_lflag &= ~(tcflag_t)TOSTOP;
	CHECK(!tcsetattr(0, TCSANOW, &tio));
}

static void shell(const char *name) {
	CHECK(setsid() == getpid());
	int s = open(name, O_RDWR);
	CHECK(s >= 0);
	CHECK(!ioctl(s, TIOCSCTTY, 0) || errno == EPERM);
	CHECK(dup2(s, 0) == 0 && dup2(s, 1) == 1 && dup2(s, 2) == 2);
	if (s > 2) close(s);
	close(master);
}

static void test_tty(void) {
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	CHECK(m >= 0 && !grantpt(m) && !unlockpt(m));
	master = m;
	char name[64];
	CHECK(!ptsname_r(m, name, sizeof name));
	int keep = open(name, O_RDWR | O_NOCTTY);  // no hangup between sessions
	CHECK(keep >= 0);
	int ready[2];
	CHECK(!pipe(ready));
	pid_t sh = fork();
	CHECK(sh >= 0);
	if (!sh) {
		int mfd = m;
		m = dup(m);  // the shell types the ^Z itself
		shell(name);
		master = mfd = m;
		close(keep);
		fcntl(master, F_SETFL, O_NONBLOCK);
		signal(SIGTTOU, SIG_IGN);
		CHECK(tcgetpgrp(0) == getpgrp());
		CHECK(tcsetpgrp(0, 999999) == -1 && (errno == ESRCH || errno == EPERM));
		// background read: SIGTTIN, then it reads once in the foreground
		pid_t j = job();
		if (!j) {
			char b[16];
			ssize_t n = read(0, b, sizeof b);
			_exit(n == 3 && !memcmp(b, "hi\n", 3) ? 0 : 1);
		}
		must_stop(j, SIGTTIN);
		CHECK(!tcsetpgrp(0, j));
		CHECK(!kill(-j, SIGCONT));
		CHECK(write(master, "hi\n", 3) == 3);
		must_exit(j, 0);
		CHECK(!tcsetpgrp(0, getpgrp()));
		drain();
		// SIGTTIN ignored or blocked: EIO
		j = job();
		if (!j) {
			signal(SIGTTIN, SIG_IGN);
			char b[4];
			if (read(0, b, sizeof b) != -1 || errno != EIO) _exit(1);
			signal(SIGTTIN, SIG_DFL);
			sigset_t set;
			sigemptyset(&set);
			sigaddset(&set, SIGTTIN);
			sigprocmask(SIG_BLOCK, &set, NULL);
			_exit(read(0, b, sizeof b) == -1 && errno == EIO ? 0 : 2);
		}
		must_exit(j, 0);
		// background write: allowed without TOSTOP, SIGTTOU with it
		j = job();
		if (!j) { signal(SIGTTOU, SIG_DFL); _exit(write(1, "a", 1) == 1 ? 0 : 1); }
		must_exit(j, 0);
		set_tostop(1);
		j = job();
		if (!j) { signal(SIGTTOU, SIG_DFL); _exit(write(1, "b", 1) == 1 ? 0 : 1); }
		must_stop(j, SIGTTOU);
		CHECK(!tcsetpgrp(0, j) && !kill(-j, SIGCONT));
		must_exit(j, 0);
		CHECK(!tcsetpgrp(0, getpgrp()));
		j = job();
		if (!j) _exit(write(1, "c", 1) == 1 ? 0 : 1);  // SIGTTOU still ignored: allowed
		must_exit(j, 0);
		set_tostop(0);
		// tcsetpgrp from the background: SIGTTOU
		j = job();
		if (!j) { signal(SIGTTOU, SIG_DFL); _exit(tcsetpgrp(0, getpgrp()) ? 1 : 0); }
		must_stop(j, SIGTTOU);
		CHECK(!kill(j, SIGKILL));
		must_die(j, SIGKILL);
		// a handler without SA_RESTART: EINTR
		j = job();
		if (!j) {
			handle(SIGTTOU, on_sig, 0);
			usr1s = 0;
			int r = tcsetpgrp(0, getpgrp());
			_exit(r == -1 && errno == EINTR && usr1s == 1 ? 0 : 1);
		}
		must_exit(j, 0);
		CHECK(tcgetpgrp(0) == getpgrp());
		// ^Z stops the foreground group, ^C kills it
		j = job();
		if (!j) {
			signal(SIGTTOU, SIG_IGN);
			tcsetpgrp(0, getpgrp());
			put(ready[1], 0);
			for (;;) pause();
		}
		get(ready[0]);
		CHECK(!tcsetpgrp(0, j));
		CHECK(write(master, "\x1a", 1) == 1);
		must_stop(j, SIGTSTP);
		CHECK(!tcsetpgrp(0, getpgrp()));
		CHECK(!tcsetpgrp(0, j) && !kill(-j, SIGCONT));
		must_continue(j);
		CHECK(write(master, "\x03", 1) == 1);
		must_die(j, SIGINT);
		CHECK(!tcsetpgrp(0, getpgrp()));
		// an orphaned group: EIO instead of stopping, and SIGTSTP is discarded
		int out[2], go[2];
		CHECK(!pipe(out) && !pipe(go));
		pid_t mid = fork();
		CHECK(mid >= 0);
		if (!mid) {
			setpgid(0, 0);
			pid_t g = fork();
			if (!g) {
				signal(SIGTTOU, SIG_DFL);
				get(go[0]);  // our parent is reaped: the group is orphaned for sure
				char b[4];
				int r = read(0, b, sizeof b) == -1 && errno == EIO;
				r |= (tcsetpgrp(0, getpgrp()) == -1 && errno == ENOTTY) << 1;  // TIOCSPGRP's EIO
				raise(SIGTSTP);
				r |= 4;
				put(out[1], r);
				_exit(0);
			}
			_exit(0);
		}
		must_exit(mid, 0);
		put(go[1], 0);
		int res = get(out[0]);
		if (res != 7) { dprintf(report, "jobctl: orphan result %d\n", res); _exit(1); }
		_exit(0);
	}
	int ws = 0;
	for (int i = 0; i < 6 && waitt(sh, &ws, 0) == -2; i++) {}
	CHECK(WIFEXITED(ws) && !WEXITSTATUS(ws));
	close(keep);
	close(m);
}

// A process group orphaned while it has a stopped member gets SIGHUP and SIGCONT.
static void test_orphan(void) {
	int out[2];
	CHECK(!pipe(out));
	pid_t mid = fork();
	CHECK(mid >= 0);
	if (!mid) {
		pid_t g = fork();
		if (!g) {
			setpgid(0, 0);
			handle(SIGHUP, on_sig, 0);
			handle(SIGCONT, on_sig, 0);
			raise(SIGSTOP);
			WAIT_FOR(hups && conts);
			put(out[1], 1);
			_exit(0);
		}
		setpgid(g, g);
		must_stop(g, SIGSTOP);
		_exit(0);
	}
	must_exit(mid, 0);
	CHECK(get(out[0]) == 1);
	close(out[0]); close(out[1]);
}

int main(int argc, char **argv) {
	if (argc > 1 && !strcmp(argv[1], "exit")) return 7;
	alarm(60);
	report = fcntl(1, F_DUPFD_CLOEXEC, 100);
	CHECK(report >= 0);
	test_stop();
	test_stop_stress();
	test_orphan();
	test_timeouts();
	test_tty();
	puts("jobctl ok");
	return 0;
}
