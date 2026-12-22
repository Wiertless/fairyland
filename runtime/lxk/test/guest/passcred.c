// SO_PASSCRED lifetime and SCM_RIGHTS truncation on AF_UNIX (values per unix(7)/cmsg(3)/recvmsg(2); valid on Linux too).
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("passcred: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)

// recvmsg into len bytes with ctl bytes of control room; *u: the SCM_CREDENTIALS, pid -1 if there is none
static ssize_t rx(int s, size_t len, size_t ctl, struct msghdr *m, struct ucred *u) {
	static char b[8], cb[CMSG_SPACE(sizeof(struct ucred))];
	static struct iovec iov;
	iov = (struct iovec){b, len};
	*m = (struct msghdr){.msg_iov = &iov, .msg_iovlen = 1, .msg_control = ctl ? cb : NULL, .msg_controllen = ctl};
	*u = (struct ucred){-1, -1, -1};
	ssize_t r = recvmsg(s, m, 0);
	struct cmsghdr *c = CMSG_FIRSTHDR(m);
	if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS && c->cmsg_len == CMSG_LEN(sizeof *u))
		memcpy(u, CMSG_DATA(c), sizeof *u);
	return r;
}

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
	// stream: data carries the sender's credentials (also for a zero-length read), end of file all-zero ones
	struct msghdr m;
	struct ucred u;
	const size_t room = CMSG_SPACE(sizeof u);
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
	CHECK(!setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
	CHECK(send(sv[1], "ab", 2, 0) == 2);
	CHECK(rx(sv[0], 0, room, &m, &u) == 0 && u.pid == getpid() && u.uid == getuid());
	CHECK(rx(sv[0], 1, room, &m, &u) == 1 && u.pid == getpid() && u.uid == getuid() && !(m.msg_flags & MSG_CTRUNC));
	CHECK(rx(sv[0], 1, 0, &m, &u) == 1 && (m.msg_flags & MSG_CTRUNC));  // no control buffer
	CHECK(send(sv[1], "ab", 2, 0) == 2);
	CHECK(rx(sv[0], 1, 20, &m, &u) == 1 && (m.msg_flags & MSG_CTRUNC));  // room for the pid only
	CHECK(m.msg_controllen == 20 && ((struct cmsghdr *)m.msg_control)->cmsg_len == 20);
	CHECK(rx(sv[0], 1, 8, &m, &u) == 1 && (m.msg_flags & MSG_CTRUNC) && m.msg_controllen == 0);
	close(sv[1]);
	CHECK(rx(sv[0], 1, room, &m, &u) == 0 && u.pid == 0 && u.uid == 0 && u.gid == 0 && m.msg_controllen == room);
	close(sv[0]);
	// datagram: an empty message carries the sender's credentials
	CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, sv));
	CHECK(!setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
	CHECK(send(sv[1], "", 0, 0) == 0);
	CHECK(rx(sv[0], 1, room, &m, &u) == 0 && u.pid == getpid() && u.uid == getuid());
	close(sv[0]); close(sv[1]);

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
		size_t want = round == 0 ? CMSG_LEN(sizeof(int)) : round == 1 ? 1 : sizeof rc;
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
