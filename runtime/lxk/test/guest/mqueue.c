// POSIX message queues: priorities, limits, waiting, and who hears of a message: a blocked receiver before the process that
// asked for a signal, whose request ends when it closes the queue. Prints "mqueue ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("mqueue FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); mq_unlink(NAME); exit(1); } } while (0)
#define NAME "/lxmq"
static volatile sig_atomic_t told, value, code;
static void on(int s, siginfo_t *i, void *c) { (void)s, (void)c; told++, value = i->si_value.sival_int, code = i->si_code; }
static struct timespec in_ms(long ms) {
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_nsec += ms % 1000 * 1000000, t.tv_sec += ms / 1000 + t.tv_nsec / 1000000000, t.tv_nsec %= 1000000000;
	return t;
}
static void settle(void) { nanosleep(&(struct timespec){0, 300000000}, NULL), nanosleep(&(struct timespec){0, 100000000}, NULL); }

int main(void) {
	struct mq_attr at = {.mq_maxmsg = 3, .mq_msgsize = 16}, cur;
	struct sigevent se = {.sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1, .sigev_value.sival_int = 77};
	struct sigaction sa = {.sa_sigaction = on, .sa_flags = SA_SIGINFO | SA_RESTART};
	char b[16];
	unsigned prio;
	int ws;
	alarm(60);
	sigaction(SIGUSR1, &sa, NULL);
	mq_unlink(NAME);
	mqd_t q = mq_open(NAME, O_RDWR | O_CREAT | O_EXCL, 0600, &at), n = mq_open(NAME, O_RDWR | O_NONBLOCK);
	CHECK(q >= 0 && n >= 0 && mq_open(NAME, O_CREAT | O_EXCL | O_RDWR, 0600, &at) == -1 && errno == EEXIST);
	CHECK(!mq_send(q, "low", 4, 1) && !mq_send(q, "high", 5, 9) && !mq_send(q, "low2", 5, 1));
	CHECK(mq_send(n, "x", 1, 0) == -1 && errno == EAGAIN && mq_send(n, "seventeen bytes..", 17, 0) == -1 && errno == EMSGSIZE);
	struct timespec t = in_ms(50);
	CHECK(mq_timedsend(q, "x", 1, 0, &t) == -1 && errno == ETIMEDOUT);
	CHECK(!mq_getattr(q, &cur) && cur.mq_curmsgs == 3 && cur.mq_maxmsg == 3 && cur.mq_msgsize == 16);
	CHECK(mq_receive(q, b, 16, &prio) == 5 && prio == 9 && !strcmp(b, "high") && mq_receive(q, b, 16, &prio) == 4 && !strcmp(b, "low"));
	CHECK(mq_receive(q, b, 16, &prio) == 5 && !strcmp(b, "low2") && mq_receive(n, b, 16, NULL) == -1 && errno == EAGAIN);
	t = in_ms(50);
	CHECK(mq_timedreceive(q, b, 16, NULL, &t) == -1 && errno == ETIMEDOUT);
	// a signal for the first message in an empty queue, once
	CHECK(!mq_notify(q, &se) && mq_notify(q, &se) == -1 && errno == EBUSY);
	pid_t p = fork();
	if (!p) { CHECK(mq_notify(q, &se) == -1 && errno == EBUSY && !mq_notify(q, NULL) && !mq_send(q, "one", 4, 0) && !mq_send(q, "two", 4, 0)); _exit(0); }
	waitpid(p, &ws, 0);
	settle();
	CHECK(!ws && told == 1 && value == 77 && code == SI_MESGQ);
	CHECK(mq_receive(q, b, 16, NULL) == 4 && mq_receive(q, b, 16, NULL) == 4);
	// somebody who waits for it gets the message, and nobody a signal
	CHECK(!mq_notify(q, &se));
	if (!(p = fork())) _exit(mq_receive(q, b, 16, NULL) != 5);
	settle();
	CHECK(!mq_send(q, "mine", 5, 0) && waitpid(p, &ws, 0) == p && !ws);
	settle();
	CHECK(told == 1);
	t = in_ms(60);
	CHECK(mq_timedreceive(q, b, 16, NULL, &t) == -1 && errno == ETIMEDOUT);  // who gave up does not wait any more
	CHECK(!mq_send(q, "for me", 7, 0));
	settle();
	CHECK(told == 2 && mq_receive(q, b, 16, NULL) == 7);
	// closing any of its descriptors ends a process's request
	CHECK(!mq_notify(q, &se) && !mq_close(n));
	if (!(p = fork())) _exit(mq_notify(q, &se) != 0);
	CHECK(waitpid(p, &ws, 0) == p && !ws);
	CHECK(!mq_notify(q, &se));  // the child has ended, and its request
	CHECK(!mq_unlink(NAME) && !mq_send(q, "still", 6, 0) && mq_receive(q, b, 16, NULL) == 6 && !mq_close(q));
	puts("mqueue ok");
	return 0;
}
