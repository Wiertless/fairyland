// AF_UNIX SOCK_SEQPACKET (Chromium/Firefox IPC, D-Bus, systemd-style daemons) and SOCK_DGRAM semantics, and
// autobind / abstract names. Prints "seqpacket ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("seqpacket FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)
#define ERR(call, e) do { errno = 0; long r_ = (long)(call); if (r_ != -1 || errno != (e)) { \
	printf("seqpacket FAIL line %d: %s = %ld errno %d, want %d\n", __LINE__, #call, r_, errno, e); exit(1); } } while (0)

static char big[300000], back[300000];

static int events_of(int fd, short want) {
	struct pollfd p = {fd, want, 0};
	CHECK(poll(&p, 1, 0) >= 0);
	return p.revents;
}

// sends n fds (and optionally own credentials) with the message
static ssize_t send_fds(int s, const void *b, size_t n, const int *fds, int nfds, int creds) {
	struct iovec iov = {(void *)b, n};
	union { struct cmsghdr h; char c[256]; } u;
	memset(&u, 0, sizeof u);
	struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1};
	size_t len = 0;
	if (nfds) {
		struct cmsghdr *c = &u.h;
		c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(nfds * 4);
		memcpy(CMSG_DATA(c), fds, nfds * 4);
		len = CMSG_SPACE(nfds * 4);
	}
	if (creds) {
		struct cmsghdr *c = (struct cmsghdr *)(u.c + len);
		struct ucred cr = {getpid(), getuid(), getgid()};
		c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_CREDENTIALS; c->cmsg_len = CMSG_LEN(sizeof cr);
		memcpy(CMSG_DATA(c), &cr, sizeof cr);
		len += CMSG_SPACE(sizeof cr);
	}
	if (len) { m.msg_control = u.c; m.msg_controllen = len; }
	return sendmsg(s, &m, 0);
}

struct got { ssize_t n; int flags, nfds, fds[8], pid; };
static struct got recv_all(int s, void *b, size_t cap, int flags) {
	struct iovec iov = {b, cap};
	union { struct cmsghdr h; char c[256]; } u;
	struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = sizeof u.c};
	struct got g = {0};
	g.n = recvmsg(s, &m, flags);
	if (g.n < 0) return g;
	g.flags = m.msg_flags;
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		if (c->cmsg_level != SOL_SOCKET) continue;
		if (c->cmsg_type == SCM_RIGHTS) {
			g.nfds = (c->cmsg_len - CMSG_LEN(0)) / 4;
			memcpy(g.fds, CMSG_DATA(c), g.nfds * 4);
		} else if (c->cmsg_type == SCM_CREDENTIALS) {
			memcpy(&g.pid, CMSG_DATA(c), 4);
		}
	}
	return g;
}

static void seq_basics(int a, int b) {
	char buf[64];
	int type = 0, one = 1;
	socklen_t tl = sizeof type;
	CHECK(!getsockopt(a, SOL_SOCKET, SO_TYPE, &type, &tl) && type == SOCK_SEQPACKET);
	// boundaries, truncation, zero length, read/write/readv/writev
	CHECK(send(a, "one", 3, 0) == 3 && write(a, "twotwo", 6) == 6 && send(a, "", 0, 0) == 0);
	CHECK(recv(b, buf, sizeof buf, 0) == 3 && !memcmp(buf, "one", 3));
	CHECK(read(b, buf, sizeof buf) == 6 && !memcmp(buf, "twotwo", 6));
	CHECK(events_of(b, POLLIN) == POLLIN);
	CHECK(recv(b, buf, sizeof buf, 0) == 0);
	CHECK(events_of(b, POLLIN | POLLOUT) == POLLOUT);
	struct iovec iov[2] = {{"ab", 2}, {"cd", 2}};
	CHECK(writev(a, iov, 2) == 4);
	char x[3] = {0}, y[3] = {0};
	struct iovec in[2] = {{x, 2}, {y, 2}};
	CHECK(readv(b, in, 2) == 4 && !strcmp(x, "ab") && !strcmp(y, "cd"));
	CHECK(send(a, "0123456789", 10, 0) == 10 && send(a, "next", 4, 0) == 4);
	struct got g = recv_all(b, buf, 4, MSG_PEEK);
	CHECK(g.n == 4 && (g.flags & MSG_TRUNC) && !memcmp(buf, "0123", 4));
	CHECK(recv(b, buf, 4, MSG_PEEK | MSG_TRUNC) == 10);
	g = recv_all(b, buf, 4, 0);
	CHECK(g.n == 4 && (g.flags & MSG_TRUNC));
	g = recv_all(b, buf, sizeof buf, 0);
	CHECK(g.n == 4 && !(g.flags & MSG_TRUNC) && !memcmp(buf, "next", 4));
	CHECK(send(a, "0123456789", 10, 0) == 10);
	CHECK(recv(b, buf, 2, MSG_TRUNC) == 10);
	ERR(recv(b, buf, sizeof buf, MSG_DONTWAIT), EAGAIN);
	// large messages keep their boundary; too large is EMSGSIZE
	CHECK(send(a, big, 100000, 0) == 100000);
	CHECK(recv(b, back, sizeof back, 0) == 100000 && !memcmp(big, back, 100000));
	ERR(send(a, big, sizeof big, 0), EMSGSIZE);
	// SCM_RIGHTS stays with its message
	int p[2], q[2];
	CHECK(!pipe(p) && !pipe(q));
	CHECK(send_fds(a, "A", 1, &p[0], 1, 0) == 1 && send(a, "B", 1, 0) == 1 && send_fds(a, "C", 1, &q[0], 1, 0) == 1);
	g = recv_all(b, buf, sizeof buf, 0);
	CHECK(g.n == 1 && buf[0] == 'A' && g.nfds == 1);
	CHECK(write(p[1], "p", 1) == 1 && read(g.fds[0], buf, 1) == 1 && buf[0] == 'p');
	close(g.fds[0]);
	g = recv_all(b, buf, sizeof buf, 0);
	CHECK(g.n == 1 && buf[0] == 'B' && g.nfds == 0);
	g = recv_all(b, buf, sizeof buf, 0);
	CHECK(g.n == 1 && buf[0] == 'C' && g.nfds == 1);
	close(g.fds[0]);
	close(p[0]); close(p[1]); close(q[0]); close(q[1]);
	// SCM_CREDENTIALS per message, the sender's
	CHECK(!setsockopt(b, SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) { close(b); _exit(send(a, "child", 5, 0) != 5 || send_fds(a, "me", 2, NULL, 0, 1) != 2); }
	int st;
	CHECK(waitpid(k, &st, 0) == k && st == 0);
	CHECK(send(a, "parent", 6, 0) == 6);
	g = recv_all(b, buf, sizeof buf, 0);
	CHECK(g.n == 5 && g.pid == k);
	g = recv_all(b, buf, sizeof buf, 0);
	CHECK(g.n == 2 && g.pid == k);
	g = recv_all(b, buf, sizeof buf, 0);
	CHECK(g.n == 6 && g.pid == getpid());
	// nonblocking sender against a full receiver: EAGAIN, never a partial message
	CHECK(!fcntl(a, F_SETFL, O_NONBLOCK));
	int sent = 0;
	while (sent < 5000 && send(a, big, 4000, 0) == 4000) sent++;
	CHECK(sent > 0 && sent < 5000 && errno == EAGAIN);
	CHECK(!(events_of(a, POLLOUT) & POLLOUT));
	for (int i = 0; i < sent; i++) CHECK(recv(b, back, sizeof back, 0) == 4000);
	CHECK(events_of(a, POLLOUT) & POLLOUT);
	// large ones neither: whole or EAGAIN, in both directions at once, and writable means that it goes
	CHECK(!fcntl(b, F_SETFL, O_NONBLOCK));
	for (int round = 0; round < 3; round++) {
		int na = 0, nb = 0;
		while (na < 100 && send(a, big, 100000, 0) == 100000) na++;
		CHECK(na > 0 && na < 100 && errno == EAGAIN && !(events_of(a, POLLOUT) & POLLOUT));
		while (nb < 100 && send(b, big + 7, 100000, MSG_DONTWAIT) == 100000) nb++;
		CHECK(nb > 0 && nb < 100 && errno == EAGAIN);
		for (int i = 0; i < na; i++) CHECK(recv(b, back, sizeof back, 0) == 100000 && !memcmp(big, back, 100000));
		ERR(recv(b, back, sizeof back, 0), EAGAIN);
		for (int i = 0; i < nb; i++) CHECK(recv(a, back, sizeof back, 0) == 100000 && !memcmp(big + 7, back, 100000));
		CHECK(events_of(a, POLLOUT) & POLLOUT);
	}
	CHECK(!fcntl(a, F_SETFL, 0) && !fcntl(b, F_SETFL, 0));
}

// threads that send large messages over one socket, blocking: none gets into another
static int many_s;
static void *many_send(void *x) {
	char *m = malloc(70000);
	memset(m, (int)(long)x, 70000);
	for (int i = 0; i < 60; i++) CHECK(send(many_s, m, (size_t)(40000 + i * 500), 0) == 40000 + i * 500);
	free(m);
	return NULL;
}
static void seq_many(void) {
	int sv[2], seen[4] = {0};
	pthread_t th[4];
	CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv));
	many_s = sv[0];
	for (long i = 0; i < 4; i++) CHECK(!pthread_create(&th[i], NULL, many_send, (void *)(i + 1)));
	for (int i = 0; i < 240; i++) {
		ssize_t n = recv(sv[1], back, sizeof back, 0);
		int who = back[0] - 1;
		CHECK(who >= 0 && who < 4 && n == 40000 + 500 * seen[who]++);
		for (ssize_t k = 0; k < n; k++) CHECK(back[k] == who + 1);
	}
	for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
	// a sender that waits for room dies of a signal like any other process
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) for (;;) send(sv[0], big, 150000, 0);
	usleep(300000);
	int st;
	CHECK(waitpid(k, &st, WNOHANG) == 0 && !kill(k, SIGTERM));
	CHECK(waitpid(k, &st, 0) == k && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
	close(sv[0]); close(sv[1]);
}

static void seq_eof(int a, int b) {
	char buf[8];
	int ep = epoll_create1(0);
	struct epoll_event ev = {.events = EPOLLIN | EPOLLRDHUP}, out;
	CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, b, &ev));
	CHECK(epoll_wait(ep, &out, 1, 0) == 0);
	CHECK(send(a, "last", 4, 0) == 4 && !close(a));
	CHECK(epoll_wait(ep, &out, 1, 1000) == 1 && (out.events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) == (EPOLLIN | EPOLLHUP | EPOLLRDHUP));
	CHECK(recv(b, buf, sizeof buf, 0) == 4);
	CHECK(recv(b, buf, sizeof buf, 0) == 0 && recv(b, buf, sizeof buf, 0) == 0);
	ERR(send(b, "x", 1, MSG_NOSIGNAL), EPIPE);
	close(b); close(ep);
}

static socklen_t abstract(struct sockaddr_un *a, const char *name) {
	memset(a, 0, sizeof *a);
	a->sun_family = AF_UNIX;
	strcpy(a->sun_path + 1, name);
	return offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name);
}

static void seq_listen(const struct sockaddr_un *sa, socklen_t len) {
	int s = socket(AF_UNIX, SOCK_SEQPACKET, 0), c = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	CHECK(s >= 0 && c >= 0);
	char buf[32];
	ERR(send(c, "x", 1, MSG_NOSIGNAL), ENOTCONN);
	ERR(recv(c, buf, sizeof buf, 0), ENOTCONN);
	CHECK(!bind(s, (const void *)sa, len) && !listen(s, 4));
	CHECK(events_of(s, POLLIN) == 0);
	CHECK(!connect(c, (const void *)sa, len));
	CHECK(events_of(s, POLLIN) == POLLIN);
	int a = accept(s, NULL, NULL), type = 0;
	socklen_t tl = sizeof type;
	CHECK(a >= 0 && !getsockopt(a, SOL_SOCKET, SO_TYPE, &type, &tl) && type == SOCK_SEQPACKET);
	CHECK(send(c, "q1", 2, 0) == 2 && send(c, "q2", 2, 0) == 2);
	CHECK(recv(a, buf, sizeof buf, 0) == 2 && recv(a, buf, sizeof buf, 0) == 2 && buf[1] == '2');
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {  // a blocked receiver gets the message, then end of file
		close(c); close(s);
		_exit(!(recv(a, buf, sizeof buf, 0) == 3 && recv(a, buf, sizeof buf, 0) == 0));
	}
	close(a);
	usleep(100000);
	CHECK(send(c, "bye", 3, 0) == 3);
	close(c); close(s);
	int st;
	CHECK(waitpid(k, &st, 0) == k && st == 0);
}

static void dgram(void) {
	int sv[2];
	char buf[64];
	CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
	CHECK(send(sv[0], big, 60000, 0) == 60000 && recv(sv[1], back, sizeof back, 0) == 60000 && !memcmp(big, back, 60000));
	CHECK(write(sv[0], "abc", 3) == 3 && send(sv[0], "defg", 4, 0) == 4);
	CHECK(recv(sv[1], buf, 2, MSG_TRUNC) == 3 && read(sv[1], buf, sizeof buf) == 4);
	ERR(send(sv[0], big, sizeof big, 0), EMSGSIZE);
	// full receiver: nonblocking EAGAIN, a blocking sender waits for room
	int n = 0;
	while (n < 100000 && send(sv[0], big, 4000, MSG_DONTWAIT) == 4000) n++;
	CHECK(n > 0 && n < 100000 && errno == EAGAIN);
	// full for every size, and poll says so
	ERR(send(sv[0], "x", 1, MSG_DONTWAIT), EAGAIN);
	CHECK(events_of(sv[0], POLLOUT) == 0);
	int next = 0;
	CHECK(!ioctl(sv[1], FIONREAD, &next) && next == 4000);
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		close(sv[1]);
		_exit(!(send(sv[0], "waited", 6, 0) == 6 && write(sv[0], "too", 3) == 3));
	}
	usleep(200000);
	int st;
	CHECK(waitpid(k, &st, WNOHANG) == 0);
	for (int i = 0; i < n; i++) CHECK(recv(sv[1], back, sizeof back, 0) == 4000);
	CHECK(recv(sv[1], buf, sizeof buf, 0) == 6 && recv(sv[1], buf, sizeof buf, 0) == 3);
	CHECK(waitpid(k, &st, 0) == k && st == 0);
	// close: no end of file; the next send is refused, later ones are not connected
	CHECK(!close(sv[0]));
	CHECK(events_of(sv[1], POLLIN) == 0);
	ERR(recv(sv[1], buf, sizeof buf, MSG_DONTWAIT), EAGAIN);
	ERR(send(sv[1], "x", 1, 0), ECONNREFUSED);
	ERR(send(sv[1], "x", 1, 0), ENOTCONN);
	close(sv[1]);
	// the same when the send is the first to hear of it; a poll or epoll that waits does not end early
	for (int how = 0; how < 5; how++) {
		CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
		int ep = epoll_create1(0);
		struct epoll_event ev = {.events = EPOLLIN}, out;
		CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &ev) && !close(sv[0]));
		struct timespec a, b;
		clock_gettime(CLOCK_MONOTONIC, &a);
		struct pollfd p = {sv[1], POLLIN, 0};
		if (how == 1) CHECK(poll(&p, 1, 200) == 0);
		if (how == 2) CHECK(epoll_wait(ep, &out, 1, 200) == 0);
		if (how == 4) {
			fd_set rd;
			struct timeval tv = {0, 200000};
			FD_ZERO(&rd);
			FD_SET(sv[1], &rd);
			CHECK(select(sv[1] + 1, &rd, NULL, NULL, &tv) == 0);
		}
		clock_gettime(CLOCK_MONOTONIC, &b);
		CHECK(!how || how == 3 || (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 >= 190);
		if (how == 3) {
			ERR(recv(sv[1], buf, 1, MSG_PEEK | MSG_DONTWAIT), EAGAIN);
			ERR(recv(sv[1], buf, 1, MSG_TRUNC | MSG_DONTWAIT), EAGAIN);
		}
		ERR(how == 2 ? write(sv[1], "x", 1) : send(sv[1], "x", 1, 0), ECONNREFUSED);
		ERR(send(sv[1], "x", 1, 0), ENOTCONN);
		close(sv[1]); close(ep);
	}
	int u = socket(AF_UNIX, SOCK_DGRAM, 0);
	ERR(send(u, "x", 1, 0), ENOTCONN);
	close(u);
}

static void names(void) {
	struct sockaddr_un a, got;
	socklen_t len = abstract(&a, "seqpacket-test/Name"), gl = sizeof got;
	int s = socket(AF_UNIX, SOCK_DGRAM, 0), t = socket(AF_UNIX, SOCK_DGRAM, 0), c = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK(!bind(s, (void *)&a, len));
	ERR(bind(t, (void *)&a, len), EADDRINUSE);
	CHECK(!getsockname(s, (void *)&got, &gl) && gl == len && !memcmp(&got, &a, len));
	// autobind: an abstract name of 5 hex digits
	memset(&got, 0, sizeof got);
	CHECK(!bind(t, (void *)&a, sizeof(sa_family_t)));
	gl = sizeof got;
	CHECK(!getsockname(t, (void *)&got, &gl) && gl == sizeof(sa_family_t) + 6 && !got.sun_path[0]);
	for (int i = 1; i <= 5; i++) CHECK(strchr("0123456789abcdef", got.sun_path[i]) && got.sun_path[i]);
	// the receiver sees the sender's abstract name; an unbound sender has none
	char buf[8];
	CHECK(sendto(t, "hi", 2, 0, (void *)&a, len) == 2);
	struct sockaddr_un from;
	socklen_t fl = sizeof from;
	CHECK(recvfrom(s, buf, sizeof buf, 0, (void *)&from, &fl) == 2 && fl == gl && !memcmp(&from, &got, gl));
	CHECK(sendto(s, "yo", 2, 0, (void *)&from, fl) == 2 && recv(t, buf, sizeof buf, 0) == 2);
	CHECK(sendto(c, "un", 2, 0, (void *)&a, len) == 2);
	fl = sizeof from;
	CHECK(recvfrom(s, buf, sizeof buf, 0, (void *)&from, &fl) == 2 && fl == 0);
	gl = sizeof got;
	CHECK(!getsockname(c, (void *)&got, &gl) && gl == sizeof(sa_family_t));
	// a name nobody ever had
	struct sockaddr_un nobody;
	socklen_t nbl = abstract(&nobody, "seqpacket-test/nobody");
	ERR(sendto(c, "x", 1, 0, (void *)&nobody, nbl), ECONNREFUSED);
	ERR(connect(c, (void *)&nobody, nbl), ECONNREFUSED);
	int v = socket(AF_UNIX, SOCK_STREAM, 0);
	ERR(connect(v, (void *)&nobody, nbl), ECONNREFUSED);
	close(v);
	// the name goes with the socket
	close(s);
	ERR(sendto(c, "x", 1, 0, (void *)&a, len), ECONNREFUSED);
	s = socket(AF_UNIX, SOCK_DGRAM, 0);
	CHECK(!bind(s, (void *)&a, len));
	close(s); close(t); close(c);
}

int main(void) {
	signal(SIGPIPE, SIG_DFL);
	alarm(60);
	for (size_t i = 0; i < sizeof big; i++) big[i] = (char)(i * 7 + i / 251);
	int sv[2];
	CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv));
	seq_basics(sv[0], sv[1]);
	seq_eof(sv[0], sv[1]);
	seq_many();
	struct sockaddr_un sa;
	socklen_t len = abstract(&sa, "seqpacket-listen");
	seq_listen(&sa, len);
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	strcpy(sa.sun_path, "/tmp/seqpacket.sock");
	unlink(sa.sun_path);
	seq_listen(&sa, sizeof sa);
	unlink(sa.sun_path);
	dgram();
	names();
	printf("seqpacket ok\n");
	return 0;
}
