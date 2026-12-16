// exit_group on the main thread while other threads poll an epoll fd (Go's compile under `go build`: the main
// goroutine exits while the netpoller thread spins in epoll_pwait). Linux kills the other threads at once; they
// must never see the process torn down under them (epoll_pwait EBADF -> Go's "netpoll failed", exit status 2).
// The child is started as the go command does it: vfork + execve. A thread that sees an error leaves a marker
// file and exits with 7.
// Storm: 200 short-lived multi-threaded children exit with their own status (from the main thread or another one),
// half of them while the parent keeps signalling them; each must end and its wait status must be that exit status. A signal that arrived
// during teardown once killed the child with the host's SIGUSR2 (lxk's KICK) instead (status 128+31).
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define MARK "/tmp/exitgroup.bad"
static int ep;

static void bad(const char *what) {
	int f = open(MARK, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (f >= 0) { (void)!write(f, what, strlen(what)); close(f); }
	syscall(SYS_exit_group, 7);
}

static void *spin(void *a) {  // non-blocking polls, as Go's sysmon/netpoll between sleeps
	struct epoll_event ev;
	for (;;) if (epoll_wait(ep, &ev, 1, 0) < 0) bad("spin\n");
}

static void *block(void *a) {  // blocked in epoll_wait when the main thread exits
	struct epoll_event ev;
	for (;;) if (epoll_wait(ep, &ev, 1, -1) < 0) bad("block\n");
}

static int code, idle[2];
static void on_usr1(int s) { (void)s; }
static void *exiter(void *a) { usleep(1000); syscall(SYS_exit_group, code); return 0; }
static void *busy(void *a) { for (;;) syscall(SYS_getpid); }  // in and out of lxk all the time
static void wait_in(int how) {  // blocks for good in one kind of host wait (a signal only restarts it)
	struct epoll_event ev;
	pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
	char c;
	for (;;) switch (how) {
	case 0: pause(); break;
	case 1: epoll_wait(ep, &ev, 1, -1); break;
	case 2: (void)!read(idle[0], &c, 1); break;
	case 3: sleep(100); break;
	default: pthread_mutex_lock(&m); pthread_cond_wait(&cv, &m); pthread_mutex_unlock(&m);  // futex
	}
}
static void *waiter(void *a) { wait_in((int)(long)a); return 0; }

// Exit status c from the main thread (c even) or another one (c odd, the main thread blocked in one of the waits);
// other threads wait in futex/epoll/read/nanosleep/ppoll or spin through syscalls.
static int storm_child(int rfd, int c) {
	code = c;
	struct sigaction sa = {.sa_handler = on_usr1, .sa_flags = SA_RESTART};
	sigaction(SIGUSR1, &sa, 0);
	struct epoll_event ev = {.events = EPOLLIN};
	if (pipe(idle) || (ep = epoll_create1(EPOLL_CLOEXEC)) < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, idle[0], &ev)) return 3;
	pthread_t t;
	for (long k = 0; k < 5; k++) pthread_create(&t, 0, waiter, (void *)k);
	pthread_create(&t, 0, busy, 0);
	(void)!write(rfd, "r", 1);  // handler installed: the parent may signal now
	close(rfd);
	if (c & 1) { pthread_create(&t, 0, exiter, 0); wait_in(c / 2 % 5); }
	usleep(1000);
	syscall(SYS_exit_group, c);
	return 0;
}

static int storm(const char *self) {
	for (int i = 0; i < 200; i++) {
		int r[2], c = i % 100 + 1;
		if (pipe(r)) return 1;
		char fd[16], cs[16];
		snprintf(fd, sizeof fd, "%d", r[1]);
		snprintf(cs, sizeof cs, "%d", c);
		pid_t pid = vfork();
		if (pid == 0) { execl(self, self, "storm", fd, cs, (char *)0); _exit(127); }
		close(r[1]);
		char x;
		if (pid < 0 || read(r[0], &x, 1) != 1) { printf("FAIL storm %d: child not ready\n", i); return 1; }
		close(r[0]);
		int st = -1, n = 0;
		pid_t w;
		// the first 100 are signalled all along (signals in teardown), the rest not (a lost wakeup is not hidden)
		while ((w = waitpid(pid, &st, WNOHANG)) == 0 && n++ < 20000) { if (i < 100) kill(pid, SIGUSR1); usleep(500); }
		if (w != pid) { printf("FAIL storm %d: child did not end\n", i); kill(pid, SIGKILL); return 1; }
		if (!WIFEXITED(st) || WEXITSTATUS(st) != c) { printf("FAIL storm %d: status %#x, want exit %d\n", i, st, c); return 1; }
	}
	return 0;
}

int main(int argc, char **argv) {
	if (argc > 3) return storm_child(atoi(argv[2]), atoi(argv[3]));
	if (argc > 1) {  // child
		int p[2];
		struct epoll_event ev = {.events = EPOLLIN};
		if (pipe(p) || (ep = epoll_create1(EPOLL_CLOEXEC)) < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev)) return 3;
		pthread_t a, b, c;
		pthread_create(&a, 0, spin, 0);
		pthread_create(&b, 0, spin, 0);
		pthread_create(&c, 0, block, 0);
		usleep(5000);
		return 0;  // exit -> exit_group from the main thread
	}
	unlink(MARK);
	for (int i = 0; i < 20; i++) {
		pid_t pid = vfork();
		if (pid == 0) { execl(argv[0], argv[0], "child", (char *)0); _exit(127); }
		int st = -1;
		if (pid < 0 || waitpid(pid, &st, 0) != pid) { puts("FAIL vfork/wait"); return 1; }
		if (st != 0) { printf("FAIL child %d status %#x\n", i, st); return 1; }
	}
	usleep(300000);  // a straggler thread of the last child would write the marker now
	if (access(MARK, F_OK) == 0) { puts("FAIL a thread saw the teardown"); return 1; }
	if (storm(argv[0])) return 1;
	puts("exitgroup ok");
	return 0;
}
