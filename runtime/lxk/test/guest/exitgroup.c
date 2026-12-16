// exit_group on the main thread while other threads poll an epoll fd (Go's compile under `go build`: the main
// goroutine exits while the netpoller thread spins in epoll_pwait). Linux kills the other threads at once; they
// must never see the process torn down under them (epoll_pwait EBADF -> Go's "netpoll failed", exit status 2).
// The child is started as the go command does it: vfork + execve. A thread that sees an error leaves a marker
// file and exits with 7.
#define _GNU_SOURCE
#include <fcntl.h>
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

int main(int argc, char **argv) {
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
	puts("exitgroup ok");
	return 0;
}
