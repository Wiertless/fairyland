// AF_NETLINK: a route dump read the way GLib's GNetworkMonitor does (length by MSG_PEEK|MSG_TRUNC, sender pid 0, a
// default route in each dump), musl's getifaddrs and if_nameindex, errors for changes, silence on a uevent socket.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("netlink: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)
struct snl { uint16_t fam, pad; uint32_t pid, groups; };
struct nlh { uint32_t len; uint16_t type, flags; uint32_t seq, pid; };
struct req { struct nlh h; uint8_t body[12]; };

int main(void) {
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
	CHECK(s >= 0);
	struct snl a = {.fam = AF_NETLINK, .groups = 0x440}, from;  // RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE
	socklen_t al = sizeof a;
	int one = 1;
	CHECK(!bind(s, (struct sockaddr *)&a, sizeof a));
	CHECK(!setsockopt(s, SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
	CHECK(!getsockname(s, (struct sockaddr *)&a, &al) && al == 12 && a.fam == AF_NETLINK && a.pid);

	struct req q = {.h = {sizeof q, 26, 0x301, 7, 0}};  // RTM_GETROUTE, NLM_F_REQUEST | NLM_F_DUMP
	CHECK(send(s, &q, sizeof q, 0) == sizeof q);
	int done = 0, routes = 0;
	while (!done) {
		struct pollfd pf = {s, POLLIN, 0};
		CHECK(poll(&pf, 1, 2000) == 1);
		struct msghdr m = {0};
		ssize_t n = recvmsg(s, &m, MSG_PEEK | MSG_TRUNC);
		CHECK(n >= 16);
		char *b = malloc((size_t)n);
		struct iovec v = {b, (size_t)n};
		m = (struct msghdr){.msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &v, .msg_iovlen = 1};
		CHECK(recvmsg(s, &m, 0) == n && !(m.msg_flags & MSG_TRUNC));
		CHECK(m.msg_namelen == 12 && from.fam == AF_NETLINK && !from.pid);
		for (ssize_t o = 0; o + 16 <= n;) {
			struct nlh h;
			memcpy(&h, b + o, sizeof h);
			CHECK(h.len >= 16 && h.len <= (size_t)(n - o) && h.seq == 7 && h.pid == a.pid);
			if (h.type == 3) done = 1;
			else { CHECK(h.type == 24); routes += !b[o + 17]; }  // RTM_NEWROUTE; dst_len 0: a default route
			o += (h.len + 3) & ~3u;
		}
		free(b);
	}
	if (getenv("LXTEST_LINUX")) routes = 1;  // a build sandbox may have none
	CHECK(routes >= 1);
	CHECK(recv(s, &q, sizeof q, MSG_DONTWAIT) == -1 && errno == EAGAIN);

	struct { struct nlh h; int32_t e; struct nlh q; char more[64]; } er;
	q.h = (struct nlh){sizeof q, 25, 5, 8, 0};  // RTM_DELROUTE, REQUEST | ACK
	CHECK(send(s, &q, sizeof q, 0) == sizeof q);
	CHECK(recv(s, &er, sizeof er, 0) >= 36 && er.h.type == 2 && er.h.seq == 8 && er.e < 0 && er.q.seq == 8);
	close(s);

	// a member by NETLINK_ADD_MEMBERSHIP (ip monitor, libnl) dumps on the same socket; no events without a change
	s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0);
	CHECK(s >= 0);
	a = (struct snl){.fam = AF_NETLINK};
	al = sizeof a;
	CHECK(!bind(s, (struct sockaddr *)&a, sizeof a) && !getsockname(s, (struct sockaddr *)&a, &al));
	int group = 1;  // RTNLGRP_LINK
	CHECK(!setsockopt(s, 270 /* SOL_NETLINK */, 1 /* NETLINK_ADD_MEMBERSHIP */, &group, sizeof group));
	int again = fork() == 0;  // a forked child shares the socket: one request and reply at a time
	if (!again) {
		int ws;
		CHECK(wait(&ws) > 0 && WIFEXITED(ws) && !WEXITSTATUS(ws));
	}
	q = (struct req){.h = {sizeof q, 18, 0x301, again ? 9u : 10u, 0}};  // RTM_GETLINK dump
	CHECK(send(s, &q, sizeof q, 0) == sizeof q);
	static char big[32768];
	int links = 0;
	for (done = 0; !done;) {
		struct pollfd pf = {s, POLLIN, 0};
		CHECK(poll(&pf, 1, 2000) == 1);
		ssize_t n = recv(s, big, sizeof big, 0);
		CHECK(n >= 16);
		for (ssize_t o = 0; o + 16 <= n;) {
			struct nlh h;
			memcpy(&h, big + o, sizeof h);
			CHECK(h.len >= 16 && h.len <= (size_t)(n - o));
			if (h.seq) {  // 0: an event of a real change
				CHECK(h.seq == (again ? 9u : 10u));
				if (h.type == 3) done = 1;
				else links += h.type == 16;
			}
			o += (h.len + 3) & ~3u;
		}
	}
	CHECK(links >= 1);
	if (again) _exit(0);
	close(s);

	struct ifaddrs *l;
	CHECK(!getifaddrs(&l));
	int lo = 0, lo4 = 0;
	for (struct ifaddrs *i = l; i; i = i->ifa_next) {
		if (strcmp(i->ifa_name, "lo")) continue;
		lo |= !!(i->ifa_flags & IFF_LOOPBACK) && (i->ifa_flags & IFF_UP);
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET)
			lo4 |= ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
			       ((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr == htonl(0xff000000);
	}
	freeifaddrs(l);
	CHECK(lo && lo4);
	struct if_nameindex *ni = if_nameindex();
	CHECK(ni && ni[0].if_index);
	if_freenameindex(ni);

	s = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 15);  // NETLINK_KOBJECT_UEVENT
	CHECK(s >= 0);
	a = (struct snl){.fam = AF_NETLINK, .groups = 1};
	CHECK(!bind(s, (struct sockaddr *)&a, sizeof a));
	char c;
	CHECK(recv(s, &c, 1, 0) == -1 && errno == EAGAIN);
	close(s);
	puts("netlink ok");
	return 0;
}
