// MSG_DONTWAIT on sockets that are themselves blocking: libwayland (client and compositor), D-Bus and PipeWire send
// this way and count on EAGAIN when the reader is slow. Prints "dontwait ok".
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static const char *what = "start";
#define CHECK(c) do { if (!(c)) { printf("dontwait FAIL (%s) line %d: %s (errno %d)\n", what, __LINE__, #c, errno); exit(1); } } while (0)

static void on_alarm(int s) {
	(void)s;
	char b[120];
	int n = snprintf(b, sizeof b, "dontwait FAIL (%s): a MSG_DONTWAIT call waited\n", what);
	(void)!write(1, b, (size_t)n);
	_exit(1);
}

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void tcp_pair(int sv[2]) {
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	socklen_t l = sizeof a;
	int s = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(s >= 0 && !bind(s, (struct sockaddr *)&a, l) && !listen(s, 1) && !getsockname(s, (struct sockaddr *)&a, &l));
	CHECK((sv[0] = socket(AF_INET, SOCK_STREAM, 0)) >= 0 && !connect(sv[0], (struct sockaddr *)&a, l));
	CHECK((sv[1] = accept(s, NULL, NULL)) >= 0);
	close(s);
}

static void pair(int type, int sv[2]) {
	if (type < 0) tcp_pair(sv);
	else CHECK(!socketpair(AF_UNIX, type, 0, sv));
	CHECK(!(fcntl(sv[0], F_GETFL) & O_NONBLOCK));
}

static char big[4 << 20];
enum { SEND, SENDMSG, SENDMMSG, WAYS };

static ssize_t put(int s, const void *b, size_t n, int way, int fd) {
	struct iovec v = {(void *)b, n};
	union { struct cmsghdr h; char c[CMSG_SPACE(sizeof(int))]; } u = {0};
	struct mmsghdr m = {.msg_hdr = {.msg_iov = &v, .msg_iovlen = 1}};
	if (way == SEND) return send(s, b, n, MSG_DONTWAIT | MSG_NOSIGNAL);
	if (fd >= 0) {
		m.msg_hdr.msg_control = u.c, m.msg_hdr.msg_controllen = sizeof u.c;
		u.h.cmsg_level = SOL_SOCKET, u.h.cmsg_type = SCM_RIGHTS, u.h.cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(&u.h), &fd, sizeof fd);
	}
	if (way == SENDMSG) return sendmsg(s, &m.msg_hdr, MSG_DONTWAIT | MSG_NOSIGNAL);
	return sendmmsg(s, &m, 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1 ? (ssize_t)m.msg_len : -1;
}

// Sends until the socket is full -> bytes queued
static size_t fill(int s, size_t unit, int way) {
	size_t all = 0;
	for (int i = 0; i < 1000000; i++) {
		errno = 0;
		ssize_t k = put(s, big, unit, way, -1);
		if (k < 0) { CHECK(errno == EAGAIN); return all; }
		CHECK(k > 0);
		all += (size_t)k;
	}
	CHECK(!"never full");
	return 0;
}

static size_t drain(int s) {
	static char b[1 << 20];
	size_t all = 0;
	for (;;) {
		ssize_t k = recv(s, b, sizeof b, MSG_DONTWAIT);
		if (k < 0) { CHECK(errno == EAGAIN); return all; }
		CHECK(k > 0);
		all += (size_t)k;
	}
}

static int writable(int s) {
	struct pollfd p = {s, POLLOUT, 0};
	CHECK(poll(&p, 1, 0) >= 0);
	return !!(p.revents & POLLOUT);
}

struct job { int s; size_t n; ssize_t r; double took; _Atomic int in; };
static void *blocking_send(void *a) {
	struct job *j = a;
	double t = now();
	j->in = 1;
	j->r = send(j->s, big, j->n, MSG_NOSIGNAL);
	j->took = now() - t;
	return NULL;
}
static void *blocking_recv(void *a) {
	struct job *j = a;
	static char b[64];
	j->in = 1;
	j->r = recv(j->s, b, sizeof b, 0);
	return NULL;
}

static void one(const char *name, int type) {
	int sv[2];
	size_t unit = 4096;
	what = name;
	for (int way = 0; way < WAYS; way++) {
		pair(type, sv);
		alarm(10);
		size_t in = fill(sv[0], unit, way);
		CHECK(in >= unit);
		CHECK(!(fcntl(sv[0], F_GETFL) & O_NONBLOCK));  // still a blocking socket for everyone else
		size_t got = 0;
		// TCP: bytes may still be on their way when the queue looks empty
		for (int i = 0; got < in && i < 200; i++) { got += drain(sv[1]); if (got < in) usleep(10000); }
		CHECK(got == in);
		for (int i = 0; !writable(sv[0]) && i < 200; i++) usleep(10000);
		CHECK(writable(sv[0]));
		CHECK(put(sv[0], "x", 1, way, -1) == 1);
		close(sv[0]), close(sv[1]);
	}
	// a thread waiting in a plain send() waits on, and does not make others wait
	pair(type, sv);
	size_t in = fill(sv[0], unit, SEND);
	struct job j = {.s = sv[0], .n = unit * 4};
	if (type == SOCK_DGRAM || type == SOCK_SEQPACKET) j.n = unit;
	pthread_t t;
	CHECK(!pthread_create(&t, NULL, blocking_send, &j));
	while (!j.in) usleep(1000);
	usleep(100000);
	errno = 0;
	double b4 = now();
	ssize_t k = put(sv[0], big, unit, SENDMSG, -1);
	CHECK(now() - b4 < 1);
	if (type < 0 && k > 0) in += (size_t)k;  // TCP's buffers empty and grow by themselves
	else CHECK(k == -1 && errno == EAGAIN);
	size_t got = 0;
	for (int i = 0; got < in + j.n && i < 500; i++) { got += drain(sv[1]); if (got < in + j.n) usleep(10000); }
	CHECK(got == in + j.n);
	CHECK(!pthread_join(t, NULL));
	CHECK(j.r == (ssize_t)j.n && j.took > 0.09);
	// the same for receiving
	struct job r = {.s = sv[1]};
	CHECK(!pthread_create(&t, NULL, blocking_recv, &r));
	while (!r.in) usleep(1000);
	usleep(50000);
	char c;
	errno = 0;
	CHECK(recv(sv[1], &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
	CHECK(put(sv[0], "abc", 3, SEND, -1) == 3);
	CHECK(!pthread_join(t, NULL) && r.r == 3);
	close(sv[0]), close(sv[1]);
	alarm(0);
}

int main(void) {
	int sv[2];
	signal(SIGALRM, on_alarm);
	one("unix stream", SOCK_STREAM);
	one("tcp", -1);
	one("unix dgram", SOCK_DGRAM);
	one("unix seqpacket", SOCK_SEQPACKET);

	what = "part of a large send";
	pair(SOCK_STREAM, sv);
	alarm(10);
	ssize_t k = put(sv[0], big, sizeof big, SENDMSG, -1);
	CHECK(k > 0 && k < (ssize_t)sizeof big);
	CHECK(drain(sv[1]) == (size_t)k);

	what = "fds on a full socket";
	fill(sv[0], 4096, SENDMSG);
	int p[2];
	CHECK(!pipe(p));
	for (int i = 0; i < 100; i++) CHECK(put(sv[0], big, 4096, SENDMSG, p[1]) == -1 && errno == EAGAIN);
	drain(sv[1]);
	CHECK(put(sv[0], "f", 1, SENDMSG, p[1]) == 1);
	char c = 0;
	struct iovec v = {&c, 1};
	union { struct cmsghdr h; char c[CMSG_SPACE(4 * sizeof(int))]; } u = {0};
	struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = sizeof u.c};
	CHECK(recvmsg(sv[1], &m, MSG_DONTWAIT) == 1 && c == 'f');
	CHECK(m.msg_controllen && u.h.cmsg_type == SCM_RIGHTS && u.h.cmsg_len == CMSG_LEN(sizeof(int)));
	int fd;
	memcpy(&fd, CMSG_DATA(&u.h), sizeof fd);
	CHECK(write(fd, "z", 1) == 1);
	close(fd), close(p[1]);
	CHECK(read(p[0], &c, 1) == 1 && c == 'z');
	CHECK(read(p[0], &c, 1) == 0);  // no copy of the write end is left from the refused sends
	alarm(0);
	puts("dontwait ok");
	return 0;
}
