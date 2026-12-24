// lxk socket test (guest, Linux aarch64 musl). Loopback only: prints "net ok" or the first failing check.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); return 1; } } while (0)

static int pair_io(int a, int b) {  // a -> b and back
	char buf[16] = {0};
	if (send(a, "ping", 4, 0) != 4 || recv(b, buf, sizeof buf, 0) != 4 || memcmp(buf, "ping", 4)) return 0;
	if (send(b, "pong", 4, 0) != 4 || recv(a, buf, sizeof buf, 0) != 4 || memcmp(buf, "pong", 4)) return 0;
	return 1;
}

static int unix_listen_connect(const struct sockaddr_un *sa, socklen_t len, int *srv, int *cli, int *acc) {
	*srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (*srv < 0 || bind(*srv, (const struct sockaddr *)sa, len) || listen(*srv, 4)) return 0;
	*cli = socket(AF_UNIX, SOCK_STREAM, 0);
	if (*cli < 0 || connect(*cli, (const struct sockaddr *)sa, len)) return 0;
	*acc = accept(*srv, NULL, NULL);
	return *acc >= 0;
}

int main(void) {
	// socketpair + SCM_RIGHTS: send a pipe's read end, read through the received fd
	int sv[2], p[2];
	// eventfd: write wakes poll, read drains, empty nonblocking read is EAGAIN
	int ev = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	CHECK(ev >= 0);
	uint64_t ev1 = 1, got64 = 0;
	struct pollfd ep = {ev, POLLIN, 0};
	CHECK(poll(&ep, 1, 0) == 0);
	CHECK(write(ev, &ev1, 8) == 8);
	CHECK(poll(&ep, 1, 1000) == 1 && (ep.revents & POLLIN));
	CHECK(read(ev, &got64, 8) == 8 && got64 == 1);
	CHECK(read(ev, &got64, 8) < 0 && errno == EAGAIN);
	close(ev);
	int sq[2];  // SOCK_SEQPACKET (glycin's D-Bus peer): creatable and carries data
	CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sq) == 0);
	CHECK(pair_io(sq[0], sq[1]));
	close(sq[0]); close(sq[1]);
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	CHECK(pair_io(sv[0], sv[1]));
	CHECK(pipe(p) == 0);
	char cbuf[CMSG_SPACE(sizeof(int))] = {0}, one = 'x';
	struct iovec iov = {&one, 1};
	struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf};
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &p[0], sizeof(int));
	CHECK(sendmsg(sv[0], &m, 0) == 1);
	memset(cbuf, 0, sizeof cbuf);
	m.msg_controllen = sizeof cbuf;
	CHECK(recvmsg(sv[1], &m, MSG_CMSG_CLOEXEC) == 1);
	c = CMSG_FIRSTHDR(&m);
	CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS);
	int got;
	memcpy(&got, CMSG_DATA(c), sizeof got);
	CHECK(got != p[0] && (fcntl(got, F_GETFD) & FD_CLOEXEC));
	CHECK(write(p[1], "fd!", 3) == 3);
	char b3[4] = {0};
	CHECK(read(got, b3, 3) == 3 && !strcmp(b3, "fd!"));

	// unix path socket (under the guest root) + getsockname
	struct sockaddr_un su = {.sun_family = AF_UNIX};
	strcpy(su.sun_path, "/tmp/lxnet.sock");
	unlink(su.sun_path);
	int s1, c1, a1;
	CHECK(unix_listen_connect(&su, sizeof su, &s1, &c1, &a1));
	CHECK(pair_io(c1, a1));
	struct sockaddr_un gn;
	socklen_t gl = sizeof gn;
	CHECK(getsockname(s1, (struct sockaddr *)&gn, &gl) == 0 && gn.sun_family == AF_UNIX && !strcmp(gn.sun_path, "/tmp/lxnet.sock"));
	CHECK(access("/tmp/lxnet.sock", F_OK) == 0);

	// abstract unix socket
	struct sockaddr_un sa = {.sun_family = AF_UNIX};
	memcpy(sa.sun_path, "\0lxnet-abstract", 15);
	int s2, c2, a2;
	CHECK(unix_listen_connect(&sa, offsetof(struct sockaddr_un, sun_path) + 15, &s2, &c2, &a2));
	CHECK(pair_io(c2, a2));

	// TCP over IPv4 loopback, options
	int ts = socket(AF_INET, SOCK_STREAM, 0), on = 1;
	CHECK(ts >= 0 && setsockopt(ts, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) == 0);
	struct sockaddr_in si = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	int ac = -1;  // sd_is_socket() asks this; without an answer sd-bus passes no descriptors
	socklen_t sl = sizeof ac;
	CHECK(getsockopt(ts, SOL_SOCKET, SO_ACCEPTCONN, &ac, &sl) == 0 && ac == 0);
	CHECK(bind(ts, (struct sockaddr *)&si, sizeof si) == 0 && listen(ts, 4) == 0);
	CHECK(getsockopt(ts, SOL_SOCKET, SO_ACCEPTCONN, &ac, &sl) == 0 && ac == 1);
	CHECK(getsockopt(a2, SOL_SOCKET, SO_ACCEPTCONN, &ac, &sl) == 0 && ac == 0);
	CHECK(getsockopt(s2, SOL_SOCKET, SO_ACCEPTCONN, &ac, &sl) == 0 && ac == 1);
	sl = sizeof si;
	CHECK(getsockname(ts, (struct sockaddr *)&si, &sl) == 0 && si.sin_family == AF_INET && si.sin_port != 0);
	int tc = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(connect(tc, (struct sockaddr *)&si, sizeof si) == 0);
	struct sockaddr_in peer;
	sl = sizeof peer;
	int ta = accept4(ts, (struct sockaddr *)&peer, &sl, SOCK_CLOEXEC | SOCK_NONBLOCK);
	CHECK(ta >= 0 && peer.sin_family == AF_INET && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
	CHECK((fcntl(ta, F_GETFL) & O_NONBLOCK) && (fcntl(ta, F_GETFD) & FD_CLOEXEC));
	char nb;
	CHECK(recv(ta, &nb, 1, 0) == -1 && errno == EAGAIN);
	{  // an accepted socket stays usable in a forked child after the parent closes its copy (dropbear, inetd style),
	   // also with unread data in it (an ssh client sends its banner at once)
		int c2 = socket(AF_INET, SOCK_STREAM, 0);
		CHECK(connect(c2, (struct sockaddr *)&si, sizeof si) == 0);
		CHECK(send(c2, "x", 1, 0) == 1);
		int d = accept(ts, NULL, NULL);  // the parent's only fd to this connection, unread data in it
		CHECK(d >= 0);
		struct sockaddr_in c2a;
		socklen_t c2l = sizeof c2a;
		CHECK(getsockname(c2, (struct sockaddr *)&c2a, &c2l) == 0);
		int want_port = ntohs(c2a.sin_port);
		pid_t ch = fork();
		if (ch == 0) {
			struct sockaddr_storage a1, a2;
			socklen_t l1 = sizeof a1, l2 = sizeof a2;
			if (getpeername(d, (struct sockaddr *)&a1, &l1)) { printf("child getpeername errno %d\n", errno); _exit(1); }
			if (getsockname(d, (struct sockaddr *)&a2, &l2)) { printf("child getsockname errno %d\n", errno); _exit(2); }
			char x = 0;
			if (recv(d, &x, 1, 0) != 1 || x != 'x') {
				printf("child recv errno %d: peer port %d (want %d), nonblock %d, fd %d\n", errno,
				       ntohs(((struct sockaddr_in *)&a1)->sin_port), want_port, !!(fcntl(d, F_GETFL) & O_NONBLOCK), d);
				_exit(4);
			}
			_exit(a1.ss_family == AF_INET && l1 == sizeof(struct sockaddr_in) ? 0 : 3);
		}
		close(d);
		int st = -1;
		CHECK(ch > 0 && waitpid(ch, &st, 0) == ch && WIFEXITED(st) && WEXITSTATUS(st) == 0);
		close(c2);
	}
	CHECK(setsockopt(tc, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on) == 0);
	int v = 0;
	sl = sizeof v;
	CHECK(getsockopt(tc, IPPROTO_TCP, TCP_NODELAY, &v, &sl) == 0 && v);
	CHECK(getsockopt(tc, SOL_SOCKET, SO_TYPE, &v, &sl) == 0 && v == SOCK_STREAM);
	CHECK(getsockopt(tc, SOL_SOCKET, SO_DOMAIN, &v, &sl) == 0 && v == AF_INET);
	CHECK(getsockopt(tc, SOL_SOCKET, SO_ERROR, &v, &sl) == 0 && v == 0);
	struct timeval tv = {2, 500000}, tv2;
	socklen_t tl = sizeof tv2;
	CHECK(setsockopt(tc, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0);
	CHECK(getsockopt(tc, SOL_SOCKET, SO_RCVTIMEO, &tv2, &tl) == 0 && tv2.tv_sec == 2 && tv2.tv_usec == 500000);
	int fl = fcntl(ta, F_GETFL);
	fcntl(ta, F_SETFL, fl & ~O_NONBLOCK);
	CHECK(pair_io(tc, ta));
	int nr = 0;
	CHECK(send(tc, "abc", 3, 0) == 3 && (usleep(50000), ioctl(ta, FIONREAD, &nr)) == 0 && nr == 3);
	char b4[4];
	CHECK(recv(ta, b4, 3, MSG_WAITALL) == 3);
	close(ta);
	usleep(50000);
	errno = 0;
	send(tc, "x", 1, MSG_NOSIGNAL);  // first send may succeed (RST not seen yet)
	usleep(50000);
	CHECK(send(tc, "x", 1, MSG_NOSIGNAL) == -1 && (errno == EPIPE || errno == ECONNRESET));

	// UDP: IPv6 dual-stack socket receives from an IPv4 sender as ::ffff:127.0.0.1
	int u6 = socket(AF_INET6, SOCK_DGRAM, 0), zero = 0;
	CHECK(u6 >= 0 && setsockopt(u6, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero) == 0);
	struct sockaddr_in6 s6 = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_ANY_INIT};
	CHECK(bind(u6, (struct sockaddr *)&s6, sizeof s6) == 0);
	sl = sizeof s6;
	CHECK(getsockname(u6, (struct sockaddr *)&s6, &sl) == 0 && s6.sin6_family == AF_INET6 && sl == sizeof s6);
	int u4 = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = s6.sin6_port, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	CHECK(sendto(u4, "dgram", 5, 0, (struct sockaddr *)&to, sizeof to) == 5);
	struct sockaddr_in6 from;
	sl = sizeof from;
	char b5[8] = {0};
	CHECK(recvfrom(u6, b5, sizeof b5, 0, (struct sockaddr *)&from, &sl) == 5 && !strcmp(b5, "dgram"));
	CHECK(from.sin6_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&from.sin6_addr));

	// non-blocking connect to a closed port: ECONNREFUSED now or via poll + SO_ERROR
	int nc = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	struct sockaddr_in closed = si;
	close(ts);
	int r = connect(nc, (struct sockaddr *)&closed, sizeof closed);
	if (r < 0 && errno == EINPROGRESS) {
		struct pollfd pf = {nc, POLLOUT, 0};
		CHECK(poll(&pf, 1, 2000) == 1);
		sl = sizeof v;
		CHECK(getsockopt(nc, SOL_SOCKET, SO_ERROR, &v, &sl) == 0 && v == ECONNREFUSED);
	} else CHECK(r < 0 && errno == ECONNREFUSED);

	// unsupported family (netlink: netlink.c), name lookup from /etc/hosts
	CHECK(socket(AF_PACKET, SOCK_RAW, 0) == -1 && errno == EAFNOSUPPORT);
	struct addrinfo *ai = NULL, hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
	CHECK(getaddrinfo("localhost", "80", &hints, &ai) == 0 && ai && ai->ai_family == AF_INET);
	freeaddrinfo(ai);
	puts("net ok");
	return 0;
}
