// Sockets, eventfds and new processes stay alive while they are handed from process to process, whatever other unix
// sockets are closed meanwhile (Darwin's collector of lost sockets, kernel.c "sockets on their way"); and nothing keeps
// a passed socket open once its receiver has closed it. Prints "scmsock ok".
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("scmsock FAIL line %d, round %d: %s (errno %d)\n", __LINE__, round_, #c, errno); fflush(stdout); _exit(1); } } while (0)

static int round_ = -1;
static _Atomic int stop;

static void *churn(void *a) {  // each close makes Darwin look for lost sockets
	(void)a;
	while (!stop) {
		int s[2];
		if (!socketpair(AF_UNIX, SOCK_STREAM, 0, s)) close(s[0]), close(s[1]);
	}
	return NULL;
}

static void send_fd(int s, const int *fd, int n) {
	char c = 'm';
	struct iovec v = {&c, 1};
	union { struct cmsghdr h; char c[CMSG_SPACE(4 * sizeof(int))]; } u = {0};
	struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = CMSG_SPACE((size_t)n * sizeof(int))};
	u.h.cmsg_level = SOL_SOCKET, u.h.cmsg_type = SCM_RIGHTS, u.h.cmsg_len = CMSG_LEN((size_t)n * sizeof(int));
	memcpy(CMSG_DATA(&u.h), fd, (size_t)n * sizeof(int));
	CHECK(sendmsg(s, &m, 0) == 1);
}
static void recv_fd(int s, int *fd, int n) {
	char c;
	struct iovec v = {&c, 1};
	union { struct cmsghdr h; char c[CMSG_SPACE(4 * sizeof(int))]; } u;
	struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = sizeof u.c};
	CHECK(recvmsg(s, &m, 0) == 1);
	CHECK(m.msg_controllen && u.h.cmsg_type == SCM_RIGHTS && u.h.cmsg_len == CMSG_LEN((size_t)n * sizeof(int)));
	memcpy(fd, CMSG_DATA(&u.h), (size_t)n * sizeof(int));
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

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void hangup(int fd) {  // the peer is closed for good: seen at once
	struct pollfd p = {fd, POLLIN, 0};
	char c;
	double t = now();
	CHECK(poll(&p, 1, 8000) == 1);
	ssize_t k = read(fd, &c, 1);
	CHECK(k == 0 || (k < 0 && errno == ECONNRESET));
	CHECK(now() - t < 2);
}

// MSG_PEEK takes nothing out of the message; the fds it gives, if any, are copies of those in it
static void peek(void) {
	int s[2], p[2], fd;
	char b = 0;
	struct stat in, st, was;
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, s) && !pipe(p) && !fstat(p[0], &in) && !fstat(0, &was));
	send_fd(s[0], p, 1);
	struct iovec v = {&b, 1};
	union { struct cmsghdr h; char c[CMSG_SPACE(4 * sizeof(int))]; } u;
	struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = sizeof u.c};
	CHECK(recvmsg(s[1], &m, MSG_PEEK) == 1 && b == 'm');
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
		memcpy(&fd, CMSG_DATA(c), sizeof fd);
		CHECK(!fstat(fd, &st) && st.st_ino == in.st_ino && S_ISFIFO(st.st_mode));
		close(fd);
	}
	CHECK(!fstat(0, &st) && st.st_ino == was.st_ino);
	recv_fd(s[1], &fd, 1);
	CHECK(write(p[1], "x", 1) == 1 && read(fd, &b, 1) == 1 && b == 'x');
	close(fd), close(p[0]), close(p[1]), close(s[0]), close(s[1]);
}

enum { ROUNDS = 600 };

// takes a socket and an eventfd each round, answers over the socket
static void receiver(int c) {
	for (round_ = 0; round_ < ROUNDS; round_++) {
		int fd[2];
		char b[8] = {0};
		uint64_t v = 0;
		usleep((useconds_t)(round_ * 37 % 300));  // the message waits: that is when it can be hit
		recv_fd(c, fd, 2);
		CHECK(read(fd[0], b, 5) == 5 && !memcmp(b, "hello", 5));
		CHECK(write(fd[0], "back", 4) == 4);
		CHECK(read(fd[1], &v, 8) == 8 && v == 7);
		CHECK(read(c, b, 1) == 1);
		close(fd[0]), close(fd[1]);
	}
	_exit(0);
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);
	alarm(100);
	peek();
	int c[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, c));
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) { close(c[0]); receiver(c[1]); }
	close(c[1]);
	pthread_t t[2];
	for (int i = 0; i < 2; i++) CHECK(!pthread_create(&t[i], NULL, churn, NULL));
	for (round_ = 0; round_ < ROUNDS; round_++) {
		int sv[2], fd[2];
		char b[8] = {0};
		uint64_t v = 7;
		if (round_ % 3 == 2) tcp_pair(sv);
		else CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
		CHECK((fd[1] = eventfd(0, 0)) >= 0);
		fd[0] = sv[1];
		CHECK(write(sv[0], "hello", 5) == 5);  // queued before it leaves: must arrive with it
		CHECK(write(fd[1], &v, 8) == 8);
		send_fd(c[0], fd, 2);
		close(fd[0]), close(fd[1]);  // from here on it is only in the message
		CHECK(read(sv[0], b, 4) == 4 && !memcmp(b, "back", 4));
		CHECK(write(c[0], "", 1) == 1);
		hangup(sv[0]);
		close(sv[0]);
	}
	int ws;
	CHECK(waitpid(k, &ws, 0) == k && WIFEXITED(ws) && !WEXITSTATUS(ws));
	// processes start and talk to the system while it goes on
	for (round_ = 1000; round_ < 1060; round_++) {
		k = fork();
		CHECK(k >= 0);
		if (!k) {
			uint64_t v = 0;
			int e = eventfd(3, 0);
			_exit(setsid() > 0 && e >= 0 && read(e, &v, 8) == 8 && v == 3 ? 42 : 1);
		}
		CHECK(waitpid(k, &ws, 0) == k && WIFEXITED(ws) && WEXITSTATUS(ws) == 42);
	}
	stop = 1;
	for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
	puts("scmsock ok");
	return 0;
}
