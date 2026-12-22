// Signals that arrive just as the process starts to wait. ppoll, pselect, epoll_pwait and sigsuspend swap the mask in
// atomically, so none may be missed: each is acknowledged before the next is sent, a lost one hangs the exchange.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("sigrace: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); fflush(stdout); _exit(1); } } while (0)

static volatile sig_atomic_t got;
static void on(int s) { (void)s; got++; }

static void waiter(int how, int n, int ack) {
	sigset_t none;
	sigemptyset(&none);
	int ep = epoll_create1(0);
	for (int i = 0; i < n; i++) {
		int r = how == 0   ? ppoll(NULL, 0, NULL, &none)
		        : how == 1 ? pselect(0, NULL, NULL, NULL, NULL, &none)
		        : how == 2 ? epoll_pwait(ep, &(struct epoll_event){0}, 1, -1, &none)
		                   : sigsuspend(&none);
		CHECK(r == -1 && errno == EINTR && got == i + 1);
		CHECK(write(ack, "", 1) == 1);
	}
	close(ep);
}

static void expect(int fd) {
	struct pollfd p = {.fd = fd, .events = POLLIN};
	char c;
	CHECK(poll(&p, 1, 5000) == 1 && read(fd, &c, 1) == 1);
}

static void *poker(void *a) {  // from a thread of the same process
	int *fd = a;
	for (int i = 0; i < 1000; i++) {
		CHECK(!kill(getpid(), SIGUSR1));
		expect(fd[0]);
	}
	return NULL;
}

int main(void) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	sigset_t usr1, old;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	sigaddset(&usr1, SIGCHLD);
	sigprocmask(SIG_BLOCK, &usr1, &old);
	signal(SIGUSR1, on);
	int p[2];
	CHECK(!pipe(p));
	for (int how = 0; how < 4; how++) {
		pid_t c = fork();
		CHECK(c >= 0);
		if (!c) { alarm(60); waiter(how, 1500, p[1]); _exit(0); }
		for (int i = 0; i < 1500; i++) {
			CHECK(!kill(c, SIGUSR1));
			expect(p[0]);
		}
		int ws;
		CHECK(waitpid(c, &ws, 0) == c && WIFEXITED(ws) && !WEXITSTATUS(ws));
	}
	pthread_t t;
	got = 0;
	alarm(60);
	CHECK(!pthread_create(&t, NULL, poker, p));  // SIGUSR1 stays blocked there
	waiter(0, 1000, p[1]);
	CHECK(!pthread_join(t, NULL));
	// SIGCHLD: a shell waiting for its children
	signal(SIGCHLD, on);
	for (int i = 0; i < 60; i++) {
		got = 0;
		pid_t c = fork();
		CHECK(c >= 0);
		if (!c) _exit(0);
		sigset_t none;
		sigemptyset(&none);
		while (!got) sigsuspend(&none);
		CHECK(waitpid(c, NULL, WNOHANG) == c);
	}
	puts("sigrace ok");
	return 0;
}
