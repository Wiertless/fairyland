// SO_PASSCRED lifetime and SCM_RIGHTS truncation on AF_UNIX (values per unix(7)/cmsg(3)/recvmsg(2); valid on Linux too).
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("passcred: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)

static int getpc(int s) { int v = -1; socklen_t l = sizeof v; return getsockopt(s, SOL_SOCKET, SO_PASSCRED, &v, &l) ? -1 : v; }

int main(void) {
	int one = 1, sv[2];
	// the flag dies with the socket: 200 sockets set and closed never exhaust anything, and a new socket starts clear
	for (int i = 0; i < 200; i++) {
		CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
		CHECK(getpc(sv[0]) == 0);
		CHECK(!setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
		CHECK(getpc(sv[0]) == 1);
		close(sv[0]); close(sv[1]);
	}
	// EOF on a SO_PASSCRED socket is a plain 0 return (Linux attaches an empty-peer cred cmsg here, lxk none: not compared)
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
	CHECK(!setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
	close(sv[1]);
	char b, cb[CMSG_SPACE(sizeof(struct ucred))] = {0};
	struct iovec iov = {&b, 1};
	struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
	CHECK(recvmsg(sv[0], &m, 0) == 0);
	close(sv[0]);

	// SCM_RIGHTS: three fds of one pipe's read end, received with room for one, then for none, then for all
	int pp[2];
	CHECK(!pipe(pp));
	for (int round = 0; round < 3; round++) {
		CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
		int fds[3] = {pp[0], pp[0], pp[0]};
		char sc[CMSG_SPACE(sizeof fds)] = {0};
		char x = 'x';
		struct iovec si = {&x, 1};
		struct msghdr sm = {.msg_iov = &si, .msg_iovlen = 1, .msg_control = sc, .msg_controllen = sizeof sc};
		struct cmsghdr *c = CMSG_FIRSTHDR(&sm);
		c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof fds);
		memcpy(CMSG_DATA(c), fds, sizeof fds);
		CHECK(sendmsg(sv[1], &sm, 0) == 1);
		char rc[CMSG_SPACE(sizeof fds) + 64] = {0};
		size_t want = round == 0 ? CMSG_SPACE(sizeof(int)) : round == 1 ? 1 : sizeof rc;
		char y = 0;
		struct iovec ri = {&y, 1};
		struct msghdr rm = {.msg_iov = &ri, .msg_iovlen = 1, .msg_control = rc, .msg_controllen = want};
		CHECK(recvmsg(sv[0], &rm, 0) == 1 && y == 'x');
		struct cmsghdr *r = CMSG_FIRSTHDR(&rm);
		if (round == 0) {  // one fd fits: MSG_CTRUNC, a header for exactly one fd, and it is usable
			CHECK(rm.msg_flags & MSG_CTRUNC);
			CHECK(r && r->cmsg_level == SOL_SOCKET && r->cmsg_type == SCM_RIGHTS && r->cmsg_len == CMSG_LEN(sizeof(int)));
			int got;
			memcpy(&got, CMSG_DATA(r), sizeof got);
			CHECK(got > 2 && got != pp[0] && write(pp[1], "k", 1) == 1);
			char k = 0;
			CHECK(read(got, &k, 1) == 1 && k == 'k');
			close(got);
		} else if (round == 1) {  // not even a header fits
			CHECK((rm.msg_flags & MSG_CTRUNC) && !r);
		} else {  // plenty of room
			CHECK(!(rm.msg_flags & MSG_CTRUNC));
			CHECK(r && r->cmsg_type == SCM_RIGHTS && r->cmsg_len == CMSG_LEN(sizeof fds));
			int got[3];
			memcpy(got, CMSG_DATA(r), sizeof got);
			for (int i = 0; i < 3; i++) { CHECK(got[i] > 2); close(got[i]); }
		}
		close(sv[0]); close(sv[1]);
	}
	puts("passcred ok");
	return 0;
}
