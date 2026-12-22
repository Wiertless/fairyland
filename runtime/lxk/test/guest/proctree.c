// Process tree: reparenting (pid 1, child subreaper), PR_SET_PDEATHSIG, zombies, setsid/setpgid rules, kill
// permissions. Pure Linux; runs as root or not. Prints "proctree ok".
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("proctree: FAIL %s (line %d, errno %d, pid %d)\n", #c, __LINE__, errno, (int)getpid()); \
	fflush(stdout); _exit(1); } } while (0)
#define WAIT_FOR(c) do { int i_ = 0; while (!(c) && i_++ < 500) msleep(10); CHECK(c); } while (0)

static void msleep(int ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	while (nanosleep(&ts, &ts) && errno == EINTR) {}
}

// waitpid with a limit: -2 if nothing came within 5 s
static pid_t waitt(pid_t p, int *ws, int opt) {
	for (int i = 0; i < 500; i++) {
		pid_t r = waitpid(p, ws, opt | WNOHANG);
		if (r) return r;
		msleep(10);
	}
	return -2;
}

static int get(int fd) {  // one int from a pipe, within 5 s
	struct pollfd p = {.fd = fd, .events = POLLIN};
	int v = -1;
	int n;
	while ((n = poll(&p, 1, 5000)) < 0 && errno == EINTR) {}
	CHECK(n == 1 && read(fd, &v, sizeof v) == sizeof v);
	return v;
}
static void put(int fd, int v) { CHECK(write(fd, &v, sizeof v) == sizeof v); }

static int exited(int ws, int code) { return WIFEXITED(ws) && WEXITSTATUS(ws) == code; }

static void must_exit0(pid_t p) {
	int ws;
	CHECK(waitt(p, &ws, 0) == p);
	CHECK(exited(ws, 0));
}

// "State:" letter of /proc/pid/status, 0 if there is no such process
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

static int slurp(const char *path, char *b, int cap) {
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	int n = (int)fread(b, 1, (size_t)cap - 1, f);
	fclose(f);
	b[n] = 0;
	return n;
}

static volatile sig_atomic_t got_chld, got_usr1;
static void on_chld(int s) { (void)s; got_chld++; }
static void on_usr1(int s) { (void)s; got_usr1++; }
static void handle(int sig, void (*f)(int)) {
	struct sigaction sa = {.sa_handler = f, .sa_flags = SA_RESTART};
	CHECK(!sigaction(sig, &sa, NULL));
}

// A grandchild whose parent exits: reports its getppid() once it changed. -> the grandchild's pid
static pid_t orphan(int out, int hold) {
	int pp[2];
	CHECK(!pipe(pp));
	pid_t mid = fork();
	CHECK(mid >= 0);
	if (!mid) {
		pid_t me = getpid();
		pid_t g = fork();
		CHECK(g >= 0);
		if (!g) {
			int i = 0;
			while (getppid() == me && i++ < 500) msleep(10);
			put(out, getppid());
			get(hold);
			_exit(7);
		}
		put(pp[1], g);
		_exit(0);
	}
	pid_t g = get(pp[0]);
	must_exit0(mid);
	close(pp[0]);
	close(pp[1]);
	return g;
}

static void test_reparent(void) {
	int out[2], hold[2];
	CHECK(!pipe(out) && !pipe(hold));
	// no subreaper above (the test runner may be one natively): the orphan leaves our tree
	pid_t g = orphan(out[1], hold[0]);
	int np = get(out[0]);
	CHECK(np != getpid() && np > 0);
	CHECK(waitpid(g, NULL, WNOHANG) == -1 && errno == ECHILD);
	put(hold[1], 0);
	WAIT_FOR(kill(g, 0) == -1);  // its new parent reaped it

	int v = 9;
	CHECK(!prctl(PR_GET_CHILD_SUBREAPER, &v) && v == 0);
	CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 1));
	CHECK(!prctl(PR_GET_CHILD_SUBREAPER, &v) && v == 1);
	handle(SIGCHLD, on_chld);
	// not inherited by fork
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) { int x = 9; _exit(!prctl(PR_GET_CHILD_SUBREAPER, &x) && x == 0 ? 0 : 1); }
	must_exit0(c);
	// an orphaned grandchild is adopted: getppid, SIGCHLD, wait4
	g = orphan(out[1], hold[0]);
	CHECK(get(out[0]) == getpid());
	got_chld = 0;
	put(hold[1], 0);
	int ws;
	CHECK(waitt(g, &ws, 0) == g && exited(ws, 7));
	WAIT_FOR(got_chld);
	// an orphaned zombie is adopted too
	int pp[2];
	CHECK(!pipe(pp));
	pid_t mid = fork();
	CHECK(mid >= 0);
	if (!mid) {
		pid_t z = fork();
		if (!z) _exit(9);
		WAIT_FOR(state(z) == 'Z');
		put(pp[1], z);
		_exit(0);
	}
	pid_t z = get(pp[0]);
	must_exit0(mid);
	CHECK(waitt(z, &ws, 0) == z && exited(ws, 9));
	CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 0));
	signal(SIGCHLD, SIG_DFL);
	close(out[0]); close(out[1]); close(hold[0]); close(hold[1]); close(pp[0]); close(pp[1]);
}

static void test_pdeathsig(void) {
	int out[2], v = -1;
	CHECK(!pipe(out));
	CHECK(!prctl(PR_SET_PDEATHSIG, 0));  // the launcher may have set one (timeout does)
	CHECK(!prctl(PR_GET_PDEATHSIG, &v) && v == 0);
	CHECK(prctl(PR_SET_PDEATHSIG, 65) == -1 && errno == EINVAL);
	pid_t mid = fork();
	CHECK(mid >= 0);
	if (!mid) {
		int ready[2];
		CHECK(!pipe(ready));
		CHECK(!prctl(PR_SET_PDEATHSIG, SIGUSR2));
		pid_t g = fork();
		CHECK(g >= 0);
		if (!g) {
			int x = -1;
			CHECK(!prctl(PR_GET_PDEATHSIG, &x) && x == 0);  // cleared by fork
			handle(SIGUSR1, on_usr1);
			CHECK(!prctl(PR_SET_PDEATHSIG, SIGUSR1));
			CHECK(!prctl(PR_GET_PDEATHSIG, &x) && x == SIGUSR1);
			put(ready[1], 0);
			WAIT_FOR(got_usr1);
			put(out[1], 1);
			_exit(0);
		}
		get(ready[0]);
		_exit(0);
	}
	CHECK(get(out[0]) == 1);
	must_exit0(mid);
	close(out[0]); close(out[1]);
}

static void test_zombie(void) {
	int hold[2], ws;
	CHECK(!pipe(hold));
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) { setpgid(0, 0); get(hold[0]); _exit(5); }
	CHECK(!setpgid(c, c) || errno == EACCES);
	int fd = (int)syscall(SYS_pidfd_open, c, 0);
	CHECK(fd >= 0);
	struct pollfd p = {.fd = fd, .events = POLLIN};
	CHECK(poll(&p, 1, 0) == 0);
	put(hold[1], 0);
	CHECK(poll(&p, 1, 5000) == 1);  // readable at exit, before the reap
	close(fd);
	CHECK(state(c) == 'Z');
	char path[64], b[512];
	snprintf(path, sizeof path, "/proc/%d/stat", (int)c);
	CHECK(slurp(path, b, sizeof b) > 0 && strstr(b, ") Z "));
	snprintf(path, sizeof path, "/proc/%d/cmdline", (int)c);
	CHECK(slurp(path, b, sizeof b) == 0);
	CHECK(!kill(c, 0));
	CHECK(!kill(c, SIGKILL));
	CHECK(getpgid(c) == c);
	CHECK(getsid(c) == getsid(0));
	CHECK(!kill(-c, 0));
	fd = (int)syscall(SYS_pidfd_open, c, 0);
	p.fd = fd;
	CHECK(fd >= 0 && poll(&p, 1, 0) == 1);
	close(fd);
	siginfo_t si = {0};
	CHECK(!waitid(P_PID, (id_t)c, &si, WEXITED | WNOWAIT) && si.si_pid == c && si.si_code == CLD_EXITED && si.si_status == 5);
	CHECK(state(c) == 'Z');
	CHECK(waitt(c, &ws, 0) == c && exited(ws, 5));
	CHECK(kill(c, 0) == -1 && errno == ESRCH);
	CHECK(state(c) == 0);
	CHECK(getpgid(c) == -1 && errno == ESRCH);
	close(hold[0]); close(hold[1]);
	// SIG_IGN: no zombie
	signal(SIGCHLD, SIG_IGN);
	c = fork();
	CHECK(c >= 0);
	if (!c) _exit(0);
	CHECK(waitpid(c, &ws, 0) == -1 && errno == ECHILD);
	WAIT_FOR(kill(c, 0) == -1);
	signal(SIGCHLD, SIG_DFL);
}

static void test_session(const char *self) {
	int ready[2], hold[2];
	CHECK(!pipe(ready) && !pipe(hold));
	CHECK(getpgid(999999) == -1 && errno == ESRCH);
	CHECK(getsid(999999) == -1 && errno == ESRCH);
	CHECK(setpgid(999999, 0) == -1 && errno == ESRCH);
	CHECK(setpgid(0, -5) == -1 && errno == EINVAL);
	CHECK(kill(999999, 0) == -1 && errno == ESRCH);
	CHECK(kill(-999999, 0) == -1 && errno == ESRCH);
	CHECK(kill(getpid(), 65) == -1 && errno == EINVAL);
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) {
		CHECK(setpgid(0, 0) == 0);
		CHECK(setsid() == -1 && errno == EPERM);  // group leader
		put(ready[1], 0);
		get(hold[0]);
		_exit(0);
	}
	get(ready[0]);
	CHECK(setpgid(getppid(), 0) == -1 && errno == ESRCH);  // not our child
	CHECK(setpgid(c, 999999) == -1 && errno == EPERM);     // no such group in our session
	CHECK(!setpgid(c, getpgrp()) && !setpgid(c, c));
	put(hold[1], 0);
	must_exit0(c);
	// a session leader cannot be moved; neither can a child in another session
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		CHECK(setsid() == getpid());
		CHECK(setpgid(0, 0) == -1 && errno == EPERM);
		CHECK(setsid() == -1 && errno == EPERM);
		put(ready[1], 0);
		get(hold[0]);
		_exit(0);
	}
	get(ready[0]);
	CHECK(setpgid(c, getpgrp()) == -1 && errno == EPERM);
	CHECK(getsid(c) == c && getpgid(c) == c);
	put(hold[1], 0);
	must_exit0(c);
	// EACCES once the child has exec'd
	close(ready[0]); close(ready[1]);
	CHECK(!pipe(ready));
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		dup2(hold[0], 0);
		dup2(ready[1], 1);
		execl(self, "proctree", "execd", (char *)NULL);
		_exit(1);
	}
	get(ready[0]);
	CHECK(setpgid(c, c) == -1 && errno == EACCES);
	put(hold[1], 0);
	must_exit0(c);
	// kill(-1) spares the caller and pid 1 (natively only safe in a throwaway pid namespace: not called)
	CHECK(!kill(1, 0) || errno == EPERM);
}

static void test_perm(void) {
	if (geteuid()) {
		CHECK(kill(1, 0) == -1 && errno == EPERM);
		return;
	}
	CHECK(!kill(1, 0) && !kill(1, SIGTERM) && !kill(1, SIGKILL) && !kill(1, 0));
	CHECK(getpgid(1) >= 0 && getsid(1) >= 0);
	char b[512];
	CHECK(slurp("/proc/1/stat", b, sizeof b) > 0 && !strncmp(b, "1 (", 3));
	CHECK(slurp("/proc/1/comm", b, sizeof b) > 0);
	CHECK(slurp("/proc/1/status", b, sizeof b) > 0 && strstr(b, "\nPPid:\t0\n"));
	CHECK(slurp("/proc/1/cmdline", b, sizeof b) > 0);
	int ready[2], hold[2];
	CHECK(!pipe(ready) && !pipe(hold));
	pid_t victim = fork();
	CHECK(victim >= 0);
	if (!victim) { put(ready[1], 0); get(hold[0]); _exit(0); }
	get(ready[0]);
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) {
		CHECK(!setuid(65534));
		CHECK(kill(victim, SIGTERM) == -1 && errno == EPERM);
		CHECK(kill(victim, 0) == -1 && errno == EPERM);
		CHECK(!kill(victim, SIGCONT));  // same session
		CHECK(kill(1, 0) == -1 && errno == EPERM);
		_exit(0);
	}
	must_exit0(c);
	put(hold[1], 0);
	must_exit0(victim);
}

int main(int argc, char **argv) {
	alarm(60);
	if (argc > 1 && !strcmp(argv[1], "execd")) {
		put(1, 0);
		get(0);
		return 0;
	}
	test_reparent();
	test_pdeathsig();
	test_zombie();
	test_session(argv[0]);
	test_perm();
	puts("proctree ok");
	return 0;
}
