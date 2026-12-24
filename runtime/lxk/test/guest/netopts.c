// Control messages and socket options (avahi, dnsmasq, mDNS, QUIC, DHCP clients, servers) and TCP half-close.
// Loopback only. Prints "netopts ok".
#define _GNU_SOURCE
#include <sys/ioctl.h>
#include <signal.h>
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("netopts FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)

static int geti(int s, int level, int name) {
	int v = -12345;
	socklen_t l = sizeof v;
	return getsockopt(s, level, name, &v, &l) ? -errno : v;
}
static int seti(int s, int level, int name, int v) { return setsockopt(s, level, name, &v, sizeof v) ? -errno : 0; }

static union { struct cmsghdr h; char c[512]; } ctl;
// the data of the control message (level, type) of the last recv, NULL: none
static void *cmsg(struct msghdr *m, int level, int type) {
	for (struct cmsghdr *c = CMSG_FIRSTHDR(m); c; c = CMSG_NXTHDR(m, c))
		if (c->cmsg_level == level && c->cmsg_type == type) return CMSG_DATA(c);
	return NULL;
}
static struct msghdr msg;
static int recv_c(int s) {
	static char b[64];
	static struct iovec iov;
	iov = (struct iovec){b, sizeof b};
	msg = (struct msghdr){.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl.c, .msg_controllen = sizeof ctl.c};
	struct pollfd p = {s, POLLIN, 0};
	CHECK(poll(&p, 1, 2000) == 1);
	return (int)recvmsg(s, &msg, 0);
}

static void udp4(void) {
	int r = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	socklen_t al = sizeof a;
	CHECK(!bind(r, (void *)&a, al) && !getsockname(r, (void *)&a, &al));
	CHECK(!seti(r, IPPROTO_IP, IP_PKTINFO, 1) && !seti(r, IPPROTO_IP, IP_RECVTTL, 1) && !seti(r, IPPROTO_IP, IP_RECVTOS, 1));
	CHECK(!seti(r, SOL_SOCKET, SO_TIMESTAMP, 1));
	CHECK(geti(r, IPPROTO_IP, IP_PKTINFO) == 1 && geti(r, IPPROTO_IP, IP_RECVTTL) == 1 && geti(r, SOL_SOCKET, SO_TIMESTAMP) == 1);
	CHECK(!seti(s, IPPROTO_IP, IP_TTL, 33) && geti(s, IPPROTO_IP, IP_TTL) == 33);
	CHECK(!seti(s, IPPROTO_IP, IP_TOS, 0x28) && geti(s, IPPROTO_IP, IP_TOS) == 0x28);
	CHECK(sendto(s, "x", 1, 0, (void *)&a, al) == 1 && recv_c(r) == 1);
	struct in_pktinfo *pi = cmsg(&msg, IPPROTO_IP, IP_PKTINFO);
	CHECK(pi && pi->ipi_ifindex == (int)if_nametoindex("lo") && pi->ipi_addr.s_addr == a.sin_addr.s_addr);
	int *ttl = cmsg(&msg, IPPROTO_IP, IP_TTL);
	CHECK(ttl && *ttl == 33);
	unsigned char *tos = cmsg(&msg, IPPROTO_IP, IP_TOS);
	CHECK(tos && *tos == 0x28);
	struct timeval *tv = cmsg(&msg, SOL_SOCKET, SCM_TIMESTAMP);
	CHECK(tv && llabs(tv->tv_sec - time(NULL)) <= 2);
	// nanoseconds instead, and a packet info sent with the datagram
	CHECK(!seti(r, SOL_SOCKET, SO_TIMESTAMP, 0) && !seti(r, SOL_SOCKET, SO_TIMESTAMPNS, 1));
	CHECK(geti(r, SOL_SOCKET, SO_TIMESTAMPNS) == 1 && geti(r, SOL_SOCKET, SO_TIMESTAMP) == 0);
	union { struct cmsghdr h; char c[CMSG_SPACE(sizeof(struct in_pktinfo))]; } u = {0};
	struct iovec iov = {"y", 1};
	struct msghdr m = {.msg_name = &a, .msg_namelen = al, .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = sizeof u.c};
	u.h = (struct cmsghdr){CMSG_LEN(sizeof(struct in_pktinfo)), IPPROTO_IP, IP_PKTINFO};
	((struct in_pktinfo *)CMSG_DATA(&u.h))->ipi_spec_dst.s_addr = htonl(INADDR_LOOPBACK);
	CHECK(sendmsg(s, &m, 0) == 1 && recv_c(r) == 1);
	struct timespec *ts = cmsg(&msg, SOL_SOCKET, SCM_TIMESTAMPNS);
	CHECK(ts && llabs(ts->tv_sec - time(NULL)) <= 2 && !cmsg(&msg, SOL_SOCKET, SCM_TIMESTAMP));
	// the error queue is empty
	CHECK(!seti(s, IPPROTO_IP, IP_RECVERR, 1) && geti(s, IPPROTO_IP, IP_RECVERR) == 1);
	char b[8];
	CHECK(sendto(r, "z", 1, 0, (void *)&a, al) == 1);
	CHECK(recv(r, b, sizeof b, MSG_ERRQUEUE | MSG_DONTWAIT) == -1 && errno == EAGAIN);
	CHECK(recv(r, b, sizeof b, 0) == 1);
	CHECK(!seti(s, IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_DO) && geti(s, IPPROTO_IP, IP_MTU_DISCOVER) == IP_PMTUDISC_DO);
	close(r); close(s);
}

static void udp6(void) {
	int r = socket(AF_INET6, SOCK_DGRAM, 0), s = socket(AF_INET6, SOCK_DGRAM, 0);
	if (r < 0) return;
	struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
	socklen_t al = sizeof a;
	if (bind(r, (void *)&a, al)) return;  // no ::1
	CHECK(!getsockname(r, (void *)&a, &al));
	CHECK(!seti(r, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1) && !seti(r, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, 1) && !seti(r, IPPROTO_IPV6, IPV6_RECVTCLASS, 1));
	CHECK(!seti(s, IPPROTO_IPV6, IPV6_UNICAST_HOPS, 44) && !seti(s, IPPROTO_IPV6, IPV6_TCLASS, 0x48));
	CHECK(sendto(s, "x", 1, 0, (void *)&a, al) == 1 && recv_c(r) == 1);
	struct in6_pktinfo *pi = cmsg(&msg, IPPROTO_IPV6, IPV6_PKTINFO);
	CHECK(pi && (int)pi->ipi6_ifindex == (int)if_nametoindex("lo") && IN6_IS_ADDR_LOOPBACK(&pi->ipi6_addr));
	int *hl = cmsg(&msg, IPPROTO_IPV6, IPV6_HOPLIMIT), *tc = cmsg(&msg, IPPROTO_IPV6, IPV6_TCLASS);
	CHECK(hl && *hl == 44 && tc && *tc == 0x48);
	close(r); close(s);
}

static void multicast(void) {
	int s = socket(AF_INET, SOCK_DGRAM, 0), lo = (int)if_nametoindex("lo");
	CHECK(!seti(s, SOL_SOCKET, SO_REUSEADDR, 1) && !seti(s, SOL_SOCKET, SO_REUSEPORT, 1) && geti(s, SOL_SOCKET, SO_REUSEPORT) == 1);
	struct ip_mreqn q = {.imr_ifindex = lo};
	q.imr_multiaddr.s_addr = inet_addr("239.255.77.7");
	CHECK(!setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &q, sizeof q));
	CHECK(setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &q, sizeof q) == -1 && errno == EADDRINUSE);
	CHECK(!setsockopt(s, IPPROTO_IP, IP_DROP_MEMBERSHIP, &q, sizeof q));
	CHECK(setsockopt(s, IPPROTO_IP, IP_DROP_MEMBERSHIP, &q, sizeof q) == -1 && errno == EADDRNOTAVAIL);
	struct ip_mreq old = {.imr_multiaddr.s_addr = q.imr_multiaddr.s_addr, .imr_interface.s_addr = htonl(INADDR_LOOPBACK)};
	CHECK(!setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &old, sizeof old) && !setsockopt(s, IPPROTO_IP, IP_DROP_MEMBERSHIP, &old, sizeof old));
	struct group_req g = {.gr_interface = (unsigned)lo};
	struct sockaddr_in *ga = (void *)&g.gr_group;
	ga->sin_family = AF_INET; ga->sin_addr = q.imr_multiaddr;
	CHECK(!setsockopt(s, IPPROTO_IP, MCAST_JOIN_GROUP, &g, sizeof g) && !setsockopt(s, IPPROTO_IP, MCAST_LEAVE_GROUP, &g, sizeof g));
	CHECK(!setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &q, sizeof q));
	CHECK(!seti(s, IPPROTO_IP, IP_MULTICAST_TTL, 3) && !seti(s, IPPROTO_IP, IP_MULTICAST_LOOP, 0) && !seti(s, IPPROTO_IP, IP_MULTICAST_ALL, 0));
	// bound to a device and back
	char name[IFNAMSIZ] = "";
	socklen_t nl = sizeof name;
	int r = setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3);
	CHECK(!r || errno == EPERM);
	if (!r) {
		CHECK(!getsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, name, &nl) && !strcmp(name, "lo"));
		CHECK(!setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, "", 0) || errno == EPERM);  // unbinding wants privilege
	}
	CHECK(setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, "nosuch0", 8) == -1 && (errno == ENODEV || errno == EPERM));
	CHECK(geti(s, SOL_SOCKET, SO_INCOMING_CPU) >= -1);
	CHECK(geti(s, SOL_SOCKET, 9999) == -ENOPROTOOPT && seti(s, IPPROTO_IP, 9999, 1) == -ENOPROTOOPT);
	CHECK(seti(s, SOL_SOCKET, SO_SNDLOWAT, 1) == -ENOPROTOOPT && geti(s, SOL_SOCKET, SO_SNDLOWAT) == 1);
	close(s);
}

static void tcp(void) {
	int l = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	socklen_t al = sizeof a;
	CHECK(!bind(l, (void *)&a, al) && !listen(l, 4) && !getsockname(l, (void *)&a, &al));
	CHECK(!connect(c, (void *)&a, al));
	int s = accept(l, NULL, NULL);
	CHECK(s >= 0);
	CHECK(!seti(c, IPPROTO_TCP, TCP_KEEPIDLE, 77) && geti(c, IPPROTO_TCP, TCP_KEEPIDLE) == 77);
	CHECK(!seti(c, IPPROTO_TCP, TCP_KEEPINTVL, 11) && geti(c, IPPROTO_TCP, TCP_KEEPINTVL) == 11);
	CHECK(!seti(c, IPPROTO_TCP, TCP_KEEPCNT, 4) && geti(c, IPPROTO_TCP, TCP_KEEPCNT) == 4);
	CHECK(!seti(c, IPPROTO_TCP, TCP_USER_TIMEOUT, 30000) && geti(c, IPPROTO_TCP, TCP_USER_TIMEOUT) == 30000);
	char cc[16] = "";
	socklen_t cl = sizeof cc;
	CHECK(!getsockopt(c, IPPROTO_TCP, TCP_CONGESTION, cc, &cl) && cc[0]);
	CHECK(!setsockopt(c, IPPROTO_TCP, TCP_CONGESTION, cc, strlen(cc)));
	CHECK(setsockopt(c, IPPROTO_TCP, TCP_CONGESTION, "nosuch", 6) == -1 && errno == ENOENT);
	// corked: nothing leaves until uncorked
	char b[64];
	CHECK(!seti(c, IPPROTO_TCP, TCP_CORK, 1) && geti(c, IPPROTO_TCP, TCP_CORK) == 1 && send(c, "cork", 4, 0) == 4);
	struct pollfd corked = {s, POLLIN, 0};
	CHECK(poll(&corked, 1, 50) == 0);
	CHECK(!seti(c, IPPROTO_TCP, TCP_CORK, 0));
	CHECK(poll(&corked, 1, 1000) == 1 && recv(s, b, sizeof b, 0) == 4);
	struct tcp_info ti;
	socklen_t tl = sizeof ti;
	memset(&ti, 0, sizeof ti);
	CHECK(!getsockopt(c, IPPROTO_TCP, TCP_INFO, &ti, &tl) && tl >= 100 && ti.tcpi_state == 1 /* ESTABLISHED */ && ti.tcpi_snd_mss > 0);
	// half-close: the peer reads the end (RDHUP, no HUP) and can still write
	int ep = epoll_create1(0);
	struct epoll_event ev = {.events = EPOLLIN | EPOLLRDHUP | EPOLLOUT}, out;
	CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, s, &ev));
	CHECK(!shutdown(c, SHUT_WR));
	usleep(50000);
	CHECK(epoll_wait(ep, &out, 1, 1000) == 1 && out.events == (EPOLLIN | EPOLLRDHUP | EPOLLOUT));
	struct pollfd p = {s, POLLIN | POLLOUT | POLLRDHUP, 0};
	CHECK(poll(&p, 1, 0) == 1 && p.revents == (POLLIN | POLLOUT | POLLRDHUP));
	CHECK(recv(s, b, sizeof b, 0) == 0 && send(s, "late", 4, 0) == 4 && recv(c, b, sizeof b, 0) == 4);
	// both directions shut: HUP
	CHECK(!shutdown(s, SHUT_WR));
	usleep(50000);
	CHECK(epoll_wait(ep, &out, 1, 1000) == 1 && (out.events & EPOLLHUP) && (out.events & EPOLLRDHUP));
	close(ep); close(c); close(s); close(l);
	// the same on a unix stream
	int sv[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv) && !shutdown(sv[0], SHUT_WR));
	p = (struct pollfd){sv[1], POLLIN | POLLOUT | POLLRDHUP, 0};
	CHECK(poll(&p, 1, 0) == 1 && p.revents == (POLLIN | POLLOUT | POLLRDHUP));
	close(sv[0]);
	p.revents = 0;
	CHECK(poll(&p, 1, 0) == 1 && (p.revents & (POLLHUP | POLLIN | POLLRDHUP)) == (POLLHUP | POLLIN | POLLRDHUP));
	close(sv[1]);
}

// Sends on sockets that are not, not yet or otherwise connected
static volatile sig_atomic_t pipes;
static void on_pipe(int s) { (void)s, pipes++; }
static void sends(void) {
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}, b = a;
	socklen_t l = sizeof a;
	char c[8] = "x";
	signal(SIGPIPE, on_pipe);
	int t = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(send(t, c, 1, 0) == -1 && errno == EPIPE && pipes == 1);
	CHECK(write(t, c, 1) == -1 && errno == EPIPE && pipes == 2);
	CHECK(send(t, c, 1, MSG_NOSIGNAL) == -1 && errno == EPIPE && pipes == 2);
	int m;
	CHECK(ioctl(t, SIOCATMARK, &m) == 0 || errno == EINVAL);
	close(t);
	signal(SIGPIPE, SIG_DFL);
	// while connecting: not yet, rather than an error (192.0.2.0/24 answers nobody; without a route: refused at once)
	a.sin_addr.s_addr = htonl(0xc0000201), a.sin_port = htons(9);
	t = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (connect(t, (struct sockaddr *)&a, sizeof a) == -1 && errno == EINPROGRESS) {
		ssize_t k = send(t, c, 1, MSG_NOSIGNAL);
		CHECK(k == -1 && (errno == EAGAIN || errno == EHOSTUNREACH || errno == ENETUNREACH || errno == ECONNREFUSED));
	}
	close(t);
	// a connected UDP socket sends to its peer and, asked to, elsewhere; it stays connected
	int s = socket(AF_INET, SOCK_DGRAM, 0), p = socket(AF_INET, SOCK_DGRAM, 0), q = socket(AF_INET, SOCK_DGRAM, 0);
	a = b;
	CHECK(!bind(p, (struct sockaddr *)&a, sizeof a) && !getsockname(p, (struct sockaddr *)&a, &l));
	CHECK(!bind(q, (struct sockaddr *)&b, sizeof b) && !getsockname(q, (struct sockaddr *)&b, &l));
	CHECK(!connect(s, (struct sockaddr *)&a, sizeof a));
	CHECK(sendto(s, "p", 1, 0, (struct sockaddr *)&a, sizeof a) == 1 && recv(p, c, 8, 0) == 1 && c[0] == 'p');
	CHECK(sendto(s, "q", 1, 0, (struct sockaddr *)&b, sizeof b) == 1 && recv(q, c, 8, 0) == 1 && c[0] == 'q');
	CHECK(send(s, "r", 1, 0) == 1 && recv(p, c, 8, 0) == 1 && c[0] == 'r');
	CHECK(sendto(s, "s", 1, 0, (struct sockaddr *)&b, (socklen_t)-1) == -1 && errno == EINVAL);
	close(s), close(p), close(q);
}

int main(void) {
	alarm(60);
	sends();
	udp4();
	udp6();
	multicast();
	tcp();
	printf("netopts ok\n");
	return 0;
}
