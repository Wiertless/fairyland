// The life of a pty: the master hears when the last slave is closed (EIO, POLLHUP), a flood of output or of input that
// nobody reads stops neither ^C nor other terminals, and no byte is lost in raw mode. Prints "ptyhup ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <utmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static const char *what = "start";
#define CHECK(c) do { if (!(c)) { printf("ptyhup FAIL (%s) line %d: %s (errno %d)\n", what, __LINE__, #c, errno); fflush(stdout); _exit(1); } } while (0)
static void late(int s) {
	(void)s;
	char b[100];
	int n = snprintf(b, sizeof b, "ptyhup FAIL (%s): hangs\n", what);
	(void)!write(1, b, (size_t)n);
	_exit(1);
}
static void test(const char *name) { what = name; alarm(12); }

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int events_of(int fd, int ms) {
	struct pollfd p = {fd, POLLIN, 0};
	CHECK(poll(&p, 1, ms) >= 0);
	return p.revents;
}

// Everything the master gives until it says EIO -> bytes
static size_t until_eio(int m, char *b, size_t cap) {
	size_t n = 0;
	for (;;) {
		ssize_t k = read(m, b + n, cap - n);
		if (k < 0) { CHECK(errno == EIO); break; }
		CHECK(k > 0);
		n += (size_t)k;
	}
	b[n] = 0;
	return n;
}

// A child with the pty as its controlling terminal, as terminals and pty.fork() start one
static pid_t session(int *m, void (*run)(void)) {
	int s;
	CHECK(!openpty(m, &s, NULL, NULL, NULL));
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) {
		close(*m);
		alarm(20);
		CHECK(!login_tty(s));
		run();
		_exit(0);
	}
	close(s);
	return p;
}

static void bye(void) { usleep(100000); (void)!write(1, "bye\n", 4); }
static void idle(void) { for (;;) pause(); }
static void flood(void) { for (;;) if (write(1, "yyyyyyyyyyyyyyy\n", 16) < 0) _exit(9); }

// A session leader with a job in a group of its own in the foreground, when the terminal goes away: the leader gets
// SIGHUP too, and writing fails without a signal
static volatile sig_atomic_t hups;
static void on_hup(int s) { (void)s; hups++; }
static void leader(void) {
	signal(SIGHUP, on_hup);
	signal(SIGTTOU, SIG_IGN);
	pid_t j = fork();
	if (!j) {
		signal(SIGHUP, SIG_DFL);
		if (setpgid(0, 0) || tcsetpgrp(0, getpid()) || write(1, "go\n", 3) != 3) _exit(1);
		for (;;) pause();
	}
	for (int i = 0; i < 500 && !hups; i++) usleep(10000);
	if (!hups) _exit(2);
	if (write(1, "x", 1) != -1 || errno != EIO) _exit(3);
	_exit(0);
}

static void raw(int fd) {
	struct termios t;
	CHECK(!tcgetattr(fd, &t));
	cfmakeraw(&t);
	CHECK(!tcsetattr(fd, TCSANOW, &t));
}

int main(void) {
	signal(SIGALRM, late);
	signal(SIGHUP, SIG_IGN);
	int m, s, ws;
	char b[4096];

	test("session ends");
	pid_t c = session(&m, bye);
	CHECK(until_eio(m, b, sizeof b - 1) == 5 && !strcmp(b, "bye\r\n"));
	CHECK(read(m, b, 1) == -1 && errno == EIO);  // and again
	CHECK(events_of(m, 0) & POLLHUP);
	CHECK(waitpid(c, &ws, 0) == c && ws == 0);
	close(m);

	test("poll sees the end");
	c = session(&m, bye);
	while (!(events_of(m, 5000) & POLLHUP)) CHECK(events_of(m, 0) & POLLIN && read(m, b, sizeof b) > 0);
	CHECK(waitpid(c, &ws, 0) == c);
	close(m);

	test("epoll sees the end");
	c = session(&m, bye);
	int ep = epoll_create1(0);
	struct epoll_event e = {.events = EPOLLIN};
	CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, m, &e));
	for (e.events = 0; !(e.events & EPOLLHUP);) {
		CHECK(epoll_wait(ep, &e, 1, 5000) == 1);
		if (e.events & EPOLLIN && read(m, b, sizeof b) < 0) CHECK(errno == EIO);
	}
	CHECK(waitpid(c, &ws, 0) == c);
	close(ep), close(m);

	test("subprocess with the slave as stdout");  // no session, as subprocess.Popen(stdout=slave)
	CHECK(!openpty(&m, &s, NULL, NULL, NULL));
	c = fork();
	if (!c) { dup2(s, 1), dup2(s, 2), close(s), close(m); execl("/bin/sh", "sh", "-c", "echo out; echo err >&2", (char *)0); _exit(127); }
	close(s);
	CHECK(until_eio(m, b, sizeof b - 1) == 10 && !strcmp(b, "out\r\nerr\r\n"));
	CHECK(waitpid(c, &ws, 0) == c && ws == 0);
	close(m);

	test("a slave that is still open");
	CHECK(!openpty(&m, &s, NULL, NULL, NULL));
	c = fork();
	if (!c) { close(m); (void)!write(s, "x", 1); _exit(0); }
	CHECK(waitpid(c, &ws, 0) == c && read(m, b, 1) == 1);
	CHECK(events_of(m, 700) == 0);
	CHECK(!fcntl(m, F_SETFL, O_NONBLOCK) && read(m, b, 1) == -1 && errno == EAGAIN);
	int s2 = open(ptsname(m), O_RDWR | O_NOCTTY);  // closed and opened again: goes on
	CHECK(s2 >= 0);
	close(s);
	usleep(100000);
	CHECK(events_of(m, 0) == 0 && write(s2, "y", 1) == 1 && events_of(m, 2000) == POLLIN && read(m, b, 1) == 1 && *b == 'y');
	close(s2), close(m);

	test("the terminal goes away");
	c = session(&m, leader);
	CHECK(read(m, b, 4) == 4 && !memcmp(b, "go\r\n", 4));
	close(m);
	CHECK(waitpid(c, &ws, 0) == c);
	CHECK(ws == 0);

	test("^C while output floods");
	c = session(&m, flood);
	usleep(300000);  // nobody reads the master: the child is stuck in write
	CHECK(waitpid(c, &ws, WNOHANG) == 0);
	double t0 = now();
	CHECK(write(m, "\x03", 1) == 1);
	CHECK(waitpid(c, &ws, 0) == c && WIFSIGNALED(ws) && WTERMSIG(ws) == SIGINT && now() - t0 < 3);
	close(m);

	test("one line without end, then ^C");  // what a line has no room for is dropped
	c = session(&m, idle);
	usleep(100000);
	memset(b, 'p', sizeof b);
	for (int i = 0; i < 10; i++) {
		CHECK(write(m, b, 2000) == 2000);
		while (events_of(m, 0) & POLLIN) CHECK(read(m, b + 2000, 2000) > 0);  // the echo
	}
	double t1 = now();
	CHECK(write(m, "\x03", 1) == 1);
	CHECK(waitpid(c, &ws, 0) == c && WIFSIGNALED(ws) && WTERMSIG(ws) == SIGINT && now() - t1 < 3);
	close(m);

	test("lines nobody reads: the writer waits, others do not");
	c = session(&m, idle);
	usleep(100000);
	CHECK(!fcntl(m, F_SETFL, O_NONBLOCK));
	size_t sent = 0;
	for (int full = 0; full < 20 && sent < 4000000;) {
		memset(b, 'p', 80), b[79] = '\n';
		ssize_t k = write(m, b, 80);
		if (k < 0) { CHECK(errno == EAGAIN); full++; usleep(10000); } else sent += (size_t)k;
		if (events_of(m, 0) & POLLIN) CHECK(read(m, b + 1000, 3000) > 0);
	}
	CHECK(sent > 4000 && sent < 4000000);
	int m2;
	pid_t d = session(&m2, bye);
	CHECK(until_eio(m2, b, sizeof b - 1) == 5);
	CHECK(waitpid(d, &ws, 0) == d);
	close(m2);
	d = session(&m2, idle);
	usleep(100000);
	CHECK(write(m2, "\x03", 1) == 1);
	CHECK(waitpid(d, &ws, 0) == d && WIFSIGNALED(ws) && WTERMSIG(ws) == SIGINT);
	close(m2);
	CHECK(!kill(c, SIGKILL) && waitpid(c, &ws, 0) == c);
	close(m);

	test("raw mode keeps every byte");
	enum { N = 300000 };
	CHECK(!openpty(&m, &s, NULL, NULL, NULL));
	raw(s);
	c = fork();
	if (!c) {  // reads slowly at first, sends back what it got
		close(m);
		unsigned i = 0;
		static unsigned char q[1024];
		while (i < N) {
			ssize_t k = read(s, q, sizeof q);
			if (k <= 0) _exit(1);
			for (ssize_t j = 0; j < k; j++, i++) if (q[j] != (unsigned char)(i * 7 % 251)) _exit(2);
			if (i < 20000) usleep(2000);
			for (ssize_t w = 0; w < k;) { ssize_t x = write(s, q + w, (size_t)(k - w)); if (x < 0) _exit(3); w += x; }
		}
		tcdrain(s);
		_exit(0);
	}
	CHECK(!fcntl(m, F_SETFL, O_NONBLOCK));
	unsigned out = 0, in = 0;
	static unsigned char q[4096];
	while (in < N) {
		struct pollfd p = {m, (short)(POLLIN | (out < N ? POLLOUT : 0)), 0};
		CHECK(poll(&p, 1, 8000) == 1);
		if (p.revents & POLLOUT) {
			size_t k = 0;
			for (; k < sizeof q && out + k < N; k++) q[k] = (unsigned char)((out + k) * 7 % 251);
			ssize_t w = write(m, q, k);
			CHECK(w > 0 || errno == EAGAIN);
			if (w > 0) out += (unsigned)w;
		}
		if (p.revents & POLLIN) {
			ssize_t k = read(m, q, sizeof q);
			CHECK(k > 0);
			for (ssize_t j = 0; j < k; j++, in++) CHECK(q[j] == (unsigned char)(in * 7 % 251));
		}
	}
	CHECK(waitpid(c, &ws, 0) == c && ws == 0);
	close(s), close(m);
	alarm(0);
	puts("ptyhup ok");
	return 0;
}
