// Threads and processes: execve from a process with several threads (by the main thread or another), a main thread
// that exits while others go on, per-thread names, and the flags of fork-type clones.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("threadexec: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); fflush(stdout); _exit(1); } } while (0)

static char self[512];
static int block_pipe[2];
static volatile int spinning, started;

static int reap(pid_t p, int opts) {
	int ws;
	for (int i = 0; i < 1000; i++) {
		pid_t r = waitpid(p, &ws, WNOHANG | opts);
		if (r == p) return ws;
		CHECK(!r);
		usleep(10000);
	}
	kill(p, SIGKILL);
	CHECK(!"child hung");
	return 0;
}

static int lines_of(const char *path, const char *prefix, char *out, size_t cap) {
	char l[256];
	FILE *f = fopen(path, "r");
	int n = 0;
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, prefix, strlen(prefix))) { n++; if (out) snprintf(out, cap, "%s", l + strlen(prefix)); }
	if (f) fclose(f);
	return n;
}

static int count_tasks(void) {
	DIR *d = opendir("/proc/self/task");
	int n = 0;
	for (struct dirent *e; d && (e = readdir(d));) n += e->d_name[0] != '.';
	if (d) closedir(d);
	return n;
}

// the image after an exec from threads: argv: after <pid>
static int after(char **argv) {
	CHECK(getpid() == atoi(argv[2]));
	CHECK(syscall(SYS_gettid) == getpid());
	char v[64] = "";
	CHECK(lines_of("/proc/self/status", "Threads:", v, sizeof v) == 1 && atoi(v) == 1);
	CHECK(count_tasks() == 1);
	sigset_t m;
	CHECK(!sigprocmask(SIG_BLOCK, NULL, &m));
	CHECK(sigismember(&m, SIGUSR2) && !sigismember(&m, SIGUSR1));  // the caller's mask
	CHECK(!sigpending(&m) && sigismember(&m, SIGUSR2));
	// threads work in the new image
	pthread_t t;
	void *ret;
	CHECK(!pthread_create(&t, NULL, (void *(*)(void *))strdup, "x") && !pthread_join(t, &ret) && !strcmp(ret, "x"));
	puts("after");
	return 0;
}

static void *t_read(void *a) { char c; __atomic_add_fetch(&started, 1, __ATOMIC_SEQ_CST); (void)!read(block_pipe[0], &c, 1); CHECK(!"read returned"); return a; }
static void *t_sleep(void *a) { __atomic_add_fetch(&started, 1, __ATOMIC_SEQ_CST); for (;;) sleep(100); return a; }
static void *t_lock(void *a) { __atomic_add_fetch(&started, 1, __ATOMIC_SEQ_CST); pthread_mutex_lock(a); CHECK(!"locked"); return a; }
static void *t_spin(void *a) { __atomic_add_fetch(&started, 1, __ATOMIC_SEQ_CST); for (;;) spinning++; return a; }  // no syscalls

static void do_exec(void) {
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR2);
	pthread_sigmask(SIG_BLOCK, &m, NULL);
	pthread_kill(pthread_self(), SIGUSR2);
	char pid[16];
	snprintf(pid, sizeof pid, "%d", getpid());
	execl("/nonexistent", "x", (char *)0);  // a failed exec: the other threads stay
	CHECK(errno == ENOENT);
	char v[64] = "";
	CHECK(lines_of("/proc/self/status", "Threads:", v, sizeof v) == 1 && atoi(v) >= 4);
	execl(self, "o", "after", pid, (char *)0);
	CHECK(!"exec failed");
}

static void *t_exec(void *a) {
	while (started < 4) usleep(1000);
	usleep(20000);
	do_exec();
	return a;
}

// by: 0 the main thread execs, 1 another thread while main blocks, 2 while main spins, 3 after main exited
static void exec_case(int by) {
	int o[2];
	CHECK(!pipe2(o, O_CLOEXEC));
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) {
		static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
		CHECK(!pipe2(block_pipe, O_CLOEXEC));
		dup2(o[1], 1);
		pthread_mutex_lock(&mx);
		pthread_t t[5];
		CHECK(!pthread_create(&t[0], NULL, t_read, NULL) && !pthread_create(&t[1], NULL, t_sleep, NULL));
		CHECK(!pthread_create(&t[2], NULL, t_lock, &mx) && !pthread_create(&t[3], NULL, t_spin, NULL));
		if (!by) {
			while (started < 4) usleep(1000);
			do_exec();
		}
		CHECK(!pthread_create(&t[4], NULL, t_exec, NULL));
		if (by == 1) for (;;) pause();
		if (by == 2) for (;;) spinning++;
		pthread_exit(NULL);
	}
	close(o[1]);
	char out[512];
	size_t n = 0;
	for (;;) {
		struct pollfd pf = {o[0], POLLIN, 0};
		CHECK(poll(&pf, 1, 20000) == 1);
		ssize_t k = read(o[0], out + n, sizeof out - 1 - n);
		if (k <= 0) break;
		n += (size_t)k;
	}
	out[n] = 0;
	close(o[0]);
	int ws = reap(p, 0);
	if (ws || strcmp(out, "after\n")) { printf("threadexec: FAIL exec case %d: status %#x '%s'\n", by, ws, out); exit(1); }
}

// ---- the main thread exits, others go on ----
static volatile sig_atomic_t got_hup;
static void on_hup(int s) { (void)s; got_hup = 1; }
static int ready_fd;
static void *lives_on(void *a) {
	usleep(50000);
	CHECK(write(ready_fd, "r", 1) == 1);  // the parent signals the process now
	for (int i = 0; i < 1000 && !got_hup; i++) usleep(5000);
	CHECK(got_hup);
	if (a) syscall(SYS_exit_group, 5);
	syscall(SYS_exit, 7);
	return NULL;
}

static void leader_case(int group) {
	int o[2];
	CHECK(!pipe2(o, O_CLOEXEC));
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) {
		signal(SIGHUP, on_hup);
		ready_fd = o[1];
		pthread_t t;
		CHECK(!pthread_create(&t, NULL, lives_on, group ? "g" : NULL));
		syscall(SYS_exit, 3);
	}
	struct pollfd pf = {o[0], POLLIN, 0};
	char b;
	CHECK(poll(&pf, 1, 10000) == 1 && read(o[0], &b, 1) == 1);
	int ws;
	CHECK(waitpid(p, &ws, WNOHANG) == 0);  // still there
	CHECK(!kill(p, SIGHUP));
	ws = reap(p, 0);
	close(o[0]);
	close(o[1]);
	// exit_group's status, else the last thread's
	if (!WIFEXITED(ws) || WEXITSTATUS(ws) != (group ? 5 : 7)) { printf("threadexec: FAIL leader exit %d: status %#x\n", group, ws); exit(1); }
}

// ---- thread names ----
static pthread_barrier_t bar;
static void *named(void *a) {
	char n[16] = "";
	CHECK(!prctl(PR_GET_NAME, n) && !strcmp(n, "leader"));  // inherited from the creator
	CHECK(!prctl(PR_SET_NAME, "a-very-long-thread-name"));
	CHECK(!prctl(PR_GET_NAME, n) && !strcmp(n, "a-very-long-thr"));
	*(pid_t *)a = (pid_t)syscall(SYS_gettid);
	pthread_barrier_wait(&bar);
	pthread_barrier_wait(&bar);  // main renames us
	CHECK(!prctl(PR_GET_NAME, n) && !strcmp(n, "by-main"));
	// a forked child is named after the thread that forked it
	pid_t p = fork();
	if (!p) {
		CHECK(!prctl(PR_GET_NAME, n) && !strcmp(n, "by-main"));
		char v[32] = "";
		CHECK(lines_of("/proc/self/comm", "", v, sizeof v) == 1 && !strcmp(v, "by-main\n"));
		_exit(0);
	}
	CHECK(reap(p, 0) == 0);
	return NULL;
}

static void comm_is(pid_t pid, pid_t tid, const char *want) {
	char path[64], v[64] = "";
	snprintf(path, sizeof path, "/proc/%d/task/%d/comm", pid, tid);
	CHECK(lines_of(path, "", v, sizeof v) == 1);
	v[strcspn(v, "\n")] = 0;
	if (strcmp(v, want)) { printf("threadexec: FAIL %s is '%s', want '%s'\n", path, v, want); exit(1); }
}

static void names(void) {
	CHECK(!prctl(PR_SET_NAME, "leader"));
	pthread_t t;
	pid_t tid = 0;
	CHECK(!pthread_barrier_init(&bar, NULL, 2) && !pthread_create(&t, NULL, named, &tid));
	pthread_barrier_wait(&bar);
	comm_is(getpid(), tid, "a-very-long-thr");
	comm_is(getpid(), getpid(), "leader");
	char v[64] = "", path[64];
	snprintf(path, sizeof path, "/proc/self/task/%d/status", tid);
	CHECK(lines_of(path, "Name:\t", v, sizeof v) == 1 && !strcmp(v, "a-very-long-thr\n"));
	// another process reads them
	pid_t p = fork();
	if (!p) { comm_is(getppid(), tid, "a-very-long-thr"); comm_is(getppid(), getppid(), "leader"); _exit(0); }
	CHECK(reap(p, 0) == 0);
	CHECK(!pthread_setname_np(t, "by-main"));  // writes /proc/self/task/TID/comm
	comm_is(getpid(), tid, "by-main");
	char n[16];
	CHECK(!pthread_getname_np(t, n, sizeof n) && !strcmp(n, "by-main"));
	CHECK(!prctl(PR_GET_NAME, n) && !strcmp(n, "leader"));
	pthread_barrier_wait(&bar);
	CHECK(!pthread_join(t, NULL));
	CHECK(!pthread_setname_np(pthread_self(), "self-set") && !prctl(PR_GET_NAME, n) && !strcmp(n, "self-set"));
}

// ---- fork-type clone ----
static long raw_clone(unsigned long flags, int *ptid, int *ctid) {
#ifdef __aarch64__
	return syscall(SYS_clone, flags, 0, ptid, 0, ctid);
#else
	return syscall(SYS_clone, flags, 0, ptid, ctid, 0);
#endif
}

static volatile sig_atomic_t got_sig;
static void on_sig(int s) { got_sig = s; }

static void clones(void) {
	static int ptid, ctid;
	signal(SIGUSR1, on_sig);
	signal(SIGCHLD, on_sig);
	ptid = ctid = 0;
	long p = raw_clone(CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID | SIGCHLD, &ptid, &ctid);
	CHECK(p >= 0);
	if (!p) _exit(ptid == 0 && ctid == syscall(SYS_gettid) && ctid == getpid() ? 0 : 1);
	CHECK(ptid == p && ctid == 0);
	CHECK(reap((pid_t)p, 0) == 0);
	for (int i = 0; i < 200 && got_sig != SIGCHLD; i++) usleep(5000);
	CHECK(got_sig == SIGCHLD);
	// another exit signal: it is sent instead of SIGCHLD, and only __WCLONE or __WALL waits see the child
	for (int sig = SIGUSR1;; sig = 0) {
		got_sig = 0;
		p = raw_clone((unsigned long)sig, NULL, NULL);
		CHECK(p >= 0);
		if (!p) { usleep(20000); _exit(0); }
		int ws;
		CHECK(waitpid((pid_t)p, &ws, WNOHANG) < 0 && errno == ECHILD);
		CHECK(reap((pid_t)p, __WCLONE) == 0);
		usleep(50000);
		CHECK(got_sig == sig);
		if (!sig) break;
	}
	// exec makes the exit signal SIGCHLD again
	got_sig = 0;
	p = raw_clone(SIGUSR1, NULL, NULL);
	CHECK(p >= 0);
	if (!p) { execl("/bin/true", "true", (char *)0); _exit(127); }
	for (int i = 0; i < 1000 && !got_sig; i++) usleep(5000);
	CHECK(got_sig == SIGCHLD);
	CHECK(reap((pid_t)p, __WALL) == 0);
	signal(SIGCHLD, SIG_DFL);
	signal(SIGUSR1, SIG_DFL);
}

int main(int argc, char **argv) {
	if (argc > 2 && !strcmp(argv[1], "after")) return after(argv);
	alarm(150);
	CHECK(readlink("/proc/self/exe", self, sizeof self - 1) > 0);
	for (int by = 0; by < 4; by++) exec_case(by);
	leader_case(0);
	leader_case(1);
	clones();
	names();
	puts("threadexec ok");
	return 0;
}
