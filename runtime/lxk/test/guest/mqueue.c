// POSIX message queues: priorities, limits and errors, blocking and timeouts across processes, mq_notify by
// signal, poll. Prints "mqueue ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("mqueue FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)
#define ERR(call, e) do { errno = 0; long r_ = (long)(call); if (r_ != -1 || errno != (e)) { \
	printf("mqueue FAIL line %d: %s = %ld errno %d, want %d\n", __LINE__, #call, r_, errno, e); exit(1); } } while (0)

static volatile sig_atomic_t notified, code, value, from;
static void on_sig(int s, siginfo_t *si, void *u) { notified++; code = si->si_code; value = si->si_value.sival_int; from = si->si_pid; }

static struct timespec soon(long ms) {
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_nsec += ms * 1000000;
	t.tv_sec += t.tv_nsec / 1000000000;
	t.tv_nsec %= 1000000000;
	return t;
}

int main(void) {
	alarm(60);
	const char *name = "/lxk-mq-test";
	mq_unlink(name);
	struct mq_attr at = {.mq_maxmsg = 4, .mq_msgsize = 128}, got;
	ERR(mq_open(name, O_RDWR), ENOENT);
	mqd_t q = mq_open(name, O_CREAT | O_EXCL | O_RDWR, 0600, &at);
	CHECK(q >= 0);
	ERR(mq_open(name, O_CREAT | O_EXCL | O_RDWR, 0600, &at), EEXIST);
	mqd_t r = mq_open(name, O_RDONLY | O_NONBLOCK), w = mq_open(name, O_WRONLY);
	CHECK(r >= 0 && w >= 0);
	CHECK(!mq_getattr(q, &got) && got.mq_maxmsg == 4 && got.mq_msgsize == 128 && got.mq_curmsgs == 0 && got.mq_flags == 0);
	CHECK(!mq_getattr(r, &got) && got.mq_flags == O_NONBLOCK);
	char b[128];
	unsigned prio;
	ERR(mq_receive(r, b, sizeof b, NULL), EAGAIN);
	ERR(mq_receive(q, b, 100, NULL), EMSGSIZE);
	ERR(mq_send(r, "x", 1, 0), EBADF);
	ERR(mq_receive(w, b, sizeof b, NULL), EBADF);
	ERR(mq_send(w, b, 129, 0), EMSGSIZE);
	struct pollfd p = {r, POLLIN, 0};
	CHECK(poll(&p, 1, 0) == 0);
	struct timespec t = soon(100);
	ERR(mq_timedreceive(q, b, sizeof b, NULL, &t), ETIMEDOUT);
	// priority order, first in first out within one
	CHECK(!mq_send(w, "low", 3, 1) && !mq_send(w, "high1", 5, 9) && !mq_send(w, "high2", 5, 9) && !mq_send(w, "", 0, 4));
	CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
	CHECK(!mq_getattr(q, &got) && got.mq_curmsgs == 4);
	t = soon(100);
	ERR(mq_timedsend(w, "full", 4, 0, &t), ETIMEDOUT);
	CHECK(mq_receive(r, b, sizeof b, &prio) == 5 && prio == 9 && !memcmp(b, "high1", 5));
	CHECK(mq_receive(r, b, sizeof b, &prio) == 5 && !memcmp(b, "high2", 5));
	CHECK(mq_receive(r, b, sizeof b, &prio) == 0 && prio == 4);
	CHECK(mq_receive(r, b, sizeof b, &prio) == 3 && prio == 1);
	CHECK(poll(&p, 1, 0) == 0);
	// notification: once, when a message arrives in an empty queue
	struct sigaction sa = {.sa_sigaction = on_sig, .sa_flags = SA_SIGINFO};
	sigaction(SIGUSR1, &sa, NULL);
	struct sigevent ev = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1, .sigev_value.sival_int = 42};
	CHECK(!mq_notify(q, &ev));
	ERR(mq_notify(q, &ev), EBUSY);
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) _exit(mq_send(w, "wake", 4, 0) || mq_send(w, "two", 3, 0));
	int st;
	while (waitpid(k, &st, 0) != k) CHECK(errno == EINTR);
	CHECK(st == 0);
	for (int i = 0; i < 100 && !notified; i++) usleep(10000);
	CHECK(notified == 1 && code == SI_MESGQ && value == 42 && from == k);
	CHECK(mq_receive(r, b, sizeof b, NULL) == 4 && mq_receive(r, b, sizeof b, NULL) == 3);
	CHECK(!mq_notify(q, &ev) && !mq_notify(q, NULL) && !mq_send(w, "quiet", 5, 0));
	usleep(50000);
	CHECK(notified == 1 && mq_receive(q, b, sizeof b, NULL) == 5);
	// a blocked receiver and a blocked sender, in other processes
	k = fork();
	if (!k) {
		char c[128];
		_exit(!(mq_receive(q, c, sizeof c, NULL) == 2));
	}
	usleep(100000);
	CHECK(!mq_send(w, "go", 2, 0) && waitpid(k, &st, 0) == k && st == 0);
	for (int i = 0; i < 4; i++) CHECK(!mq_send(w, "f", 1, 0));
	k = fork();
	if (!k) _exit(mq_send(w, "fifth", 5, 0) != 0);
	usleep(100000);
	CHECK(waitpid(k, &st, WNOHANG) == 0);
	CHECK(mq_receive(q, b, sizeof b, NULL) == 1 && waitpid(k, &st, 0) == k && st == 0);
	struct mq_attr nb = {.mq_flags = O_NONBLOCK};
	CHECK(!mq_setattr(q, &nb, &got) && got.mq_flags == 0 && !mq_getattr(q, &got) && got.mq_flags == O_NONBLOCK);
	// unlinked: the name goes, open descriptors work on
	CHECK(!mq_unlink(name));
	ERR(mq_unlink(name), ENOENT);
	ERR(mq_open(name, O_RDONLY), ENOENT);
	CHECK(mq_receive(r, b, sizeof b, NULL) == 1);
	CHECK(!mq_close(q) && !mq_close(r) && !mq_close(w));
	// defaults
	q = mq_open(name, O_CREAT | O_RDWR, 0600, NULL);
	CHECK(q >= 0 && !mq_getattr(q, &got) && got.mq_maxmsg == 10 && got.mq_msgsize == 8192);
	static char big[8192], back[8192];
	memset(big, 7, sizeof big);
	CHECK(!mq_send(q, big, sizeof big, 0) && mq_receive(q, back, sizeof back, NULL) == 8192 && !memcmp(big, back, 8192));
	CHECK(!mq_close(q) && !mq_unlink(name));
	printf("mqueue ok\n");
	return 0;
}
