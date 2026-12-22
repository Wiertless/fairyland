// Signals that arrive just as the process starts to wait. ppoll, pselect, epoll_pwait and sigsuspend swap the mask in
// atomically, so none may be missed: each is acknowledged before the next is sent, a lost one hangs the exchange.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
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

// A signal that every thread blocks, or that is ignored, sent again and again: no call hears of it, and none of the
// timed ones gets shorter or longer
static volatile int quiet;
static void *pester(void *a) {
	(void)a;
	while (!quiet) { kill(getpid(), SIGUSR2); kill(getpid(), SIGWINCH); usleep(7000); }
	return NULL;
}
static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
#define TIMED(call, want) do { double t0 = now(); errno = 0; long r_ = (long)(call); double d = now() - t0; \
	if (r_ != (want) || d < 0.119 || d > 0.4) { printf("sigrace: FAIL %s = %ld, errno %d, after %.3f s (line %d)\n", #call, r_, errno, d, __LINE__); _exit(1); } } while (0)

static void undisturbed(void) {
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR2);
	CHECK(!pthread_sigmask(SIG_BLOCK, &s, NULL));
	pthread_t t;
	CHECK(!pthread_create(&t, NULL, pester, NULL));
	struct timespec ts = {0, 120000000}, end;
	struct timeval tv = {0, 120000};
	int ep = epoll_create1(0), sv[2], p[2];
	struct epoll_event ev;
	sem_t sem;
	char c;
	CHECK(ep >= 0 && !socketpair(AF_UNIX, SOCK_STREAM, 0, sv) && !pipe(p) && !sem_init(&sem, 0, 0));
	CHECK(!setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv));
	TIMED(nanosleep(&ts, NULL), 0);
	TIMED(clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL), 0);
	TIMED(poll(NULL, 0, 120), 0);
	TIMED(select(0, NULL, NULL, NULL, &tv), 0);
	TIMED(epoll_wait(ep, &ev, 1, 120), 0);
	TIMED(epoll_pwait(ep, &ev, 1, 120, &s), 0);
	clock_gettime(CLOCK_REALTIME, &end);
	end.tv_nsec += 120000000;
	if (end.tv_nsec >= 1000000000) end.tv_sec++, end.tv_nsec -= 1000000000;
	TIMED(sem_timedwait(&sem, &end), -1);
	CHECK(errno == ETIMEDOUT);
	double t0 = now();
	CHECK(recv(sv[0], &c, 1, 0) == -1 && errno == EAGAIN && now() - t0 > 0.119);
	pid_t k = fork();
	if (!k) { usleep(120000); _exit(write(p[1], "x", 1) != 1); }
	TIMED(read(p[0], &c, 1), 1);
	int ws;
	CHECK(waitpid(k, &ws, 0) == k && ws == 0);
	k = fork();
	if (!k) { usleep(150000); _exit(0); }
	TIMED(waitpid(k, &ws, 0), k);
	quiet = 1;
	CHECK(!pthread_join(t, NULL));
	signal(SIGUSR2, SIG_IGN);  // the one still pending goes
	close(ep), close(sv[0]), close(sv[1]), close(p[0]), close(p[1]);
}

// Signals for threads that are just ending: delivered or ESRCH, nothing else happens
static _Atomic int brief_tid;
static void *brief(void *a) { (void)a; brief_tid = (int)syscall(SYS_gettid); return NULL; }
static void ending(void) {
	signal(SIGUSR1, on);
	for (int i = 0; i < 3000; i++) {
		pthread_t t;
		brief_tid = 0;
		CHECK(!pthread_create(&t, NULL, brief, NULL));
		while (!brief_tid) {}
		int r = 0;
		for (int k = 0; k < 100000 && !(r = (int)syscall(SYS_tgkill, getpid(), brief_tid, SIGUSR1)); k++) {}
		CHECK(r == -1 && errno == ESRCH);
		CHECK(!pthread_join(t, NULL));
	}
}

int main(void) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	ending();
	undisturbed();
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
