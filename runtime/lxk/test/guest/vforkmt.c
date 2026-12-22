// vfork suspends only the calling thread: the parent's other threads keep running on the parent's fd table,
// signal actions and cwd while the child changes its own copies and execs (go build: the go command's netpoller
// polled its epoll fd while a vfork child's exec closed the EPOLL_CLOEXEC copy -> epoll_pwait EBADF, "netpoll failed").
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

static int ep;
static atomic_int stop, bad, got;

static void *poller(void *a) {
	struct epoll_event ev;
	while (!stop) {
		if (epoll_wait(ep, &ev, 1, 0) < 0 && errno != EINTR) { bad = 1; perror("epoll_wait"); }
		if (fcntl(ep, F_GETFD) != FD_CLOEXEC) { bad = 2; perror("fcntl"); }
	}
	return 0;
}

static void on_usr1(int s) { got++; }
static void *raiser(void *a) { pthread_kill(*(pthread_t *)a, SIGUSR1); return 0; }

int main(void) {
	int p[2], keep;
	char cwd0[256], cwd1[256];
	struct epoll_event ev = {.events = EPOLLIN};
	if (pipe(p) || (ep = epoll_create1(EPOLL_CLOEXEC)) < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev)) { puts("FAIL setup"); return 1; }
	if ((keep = dup(p[1])) < 0 || chdir("/tmp") || !getcwd(cwd0, sizeof cwd0)) { puts("FAIL setup2"); return 1; }
	struct sigaction sa = {.sa_handler = on_usr1};
	sigaction(SIGUSR1, &sa, 0);
	pthread_t th;
	pthread_create(&th, 0, poller, 0);
	for (int i = 0; i < 50; i++) {
		pid_t pid = vfork();
		if (pid == 0) {
			signal(SIGUSR1, SIG_DFL);
			if (chdir("/")) _exit(3);
			close(keep);
			if (i & 1) _exit(0);
			execl("/bin/true", "true", (char *)0);
			_exit(127);
		}
		int st = -1;
		if (pid < 0 || waitpid(pid, &st, 0) != pid || st != 0) { printf("FAIL child %d status %#x\n", i, st); return 1; }
		// the parent's handler, seen from another thread while the parent runs again
		pthread_t r;
		pthread_create(&r, 0, raiser, &th);
		pthread_join(r, 0);
		// standard signals coalesce (as on Linux): wait for this one to run before raising the next
		for (int w = 0; got < i + 1 && w < 2000; w++) usleep(1000);
	}
	usleep(20000);
	stop = 1;
	pthread_join(th, 0);
	if (bad) { printf("FAIL poller saw %s\n", bad == 1 ? "epoll_wait error" : "a bad epoll fd"); return 1; }
	if (got != 50) { printf("FAIL SIGUSR1 handler ran %d/50\n", got); return 1; }
	if (!getcwd(cwd1, sizeof cwd1) || strcmp(cwd0, cwd1)) { printf("FAIL cwd %s\n", cwd1); return 1; }
	if (fcntl(keep, F_GETFD) < 0 || write(keep, "x", 1) != 1) { puts("FAIL fd closed by the child"); return 1; }
	struct sigaction cur;
	sigaction(SIGUSR1, 0, &cur);
	if (cur.sa_handler != on_usr1) { puts("FAIL SIGUSR1 action reset by the child"); return 1; }
	puts("vforkmt ok");
	return 0;
}
