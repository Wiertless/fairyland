// lxk guest test: sendmmsg and recvmmsg: lengths, partial results, MSG_WAITFORONE, MSG_DONTWAIT, the timeout (checked
// after each datagram only), errors.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); return 1; } } while (0)

static char buf[4][16];
static struct iovec iov[4];
static struct mmsghdr m[4];
static void setup(void) {
	memset(m, 0, sizeof m);
	for (int i = 0; i < 4; i++) {
		iov[i] = (struct iovec){buf[i], sizeof buf[i]};
		m[i].msg_hdr.msg_iov = &iov[i];
		m[i].msg_hdr.msg_iovlen = 1;
	}
}
// the raw call: musl's recvmmsg works on a copy of the timeout
static int rcv(int fd, int n, int flags, struct timespec *to) { return (int)syscall(SYS_recvmmsg, fd, m, n, flags, to); }

int main(void) {
	alarm(30);
	int s[2];
	CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, s) == 0);
	setup();
	for (int i = 0; i < 3; i++) { memset(buf[i], 'a' + i, 3 + i); iov[i].iov_len = 3 + i; }
	CHECK(sendmmsg(s[0], m, 3, 0) == 3);
	CHECK(m[0].msg_len == 3 && m[1].msg_len == 4 && m[2].msg_len == 5);
	setup();
	memset(buf, 0, sizeof buf);
	CHECK(rcv(s[1], 4, MSG_DONTWAIT, NULL) == 3);
	CHECK(m[0].msg_len == 3 && m[2].msg_len == 5 && !memcmp(buf[2], "ccccc", 5));
	CHECK(rcv(s[1], 4, MSG_DONTWAIT, NULL) == -1 && errno == EAGAIN);
	// MSG_WAITFORONE: blocks for the first only
	if (fork() == 0) { usleep(100000); send(s[0], "x", 1, 0); _exit(0); }
	CHECK(rcv(s[1], 4, MSG_WAITFORONE, NULL) == 1 && m[0].msg_len == 1);
	wait(NULL);
	// the timeout is only looked at between datagrams: two come, the second after it ran out
	struct timespec to = {0, 100000000};
	if (fork() == 0) { send(s[0], "1", 1, 0); usleep(300000); send(s[0], "2", 1, 0); usleep(200000); send(s[0], "3", 1, 0); _exit(0); }
	CHECK(rcv(s[1], 3, 0, &to) == 2 && to.tv_sec == 0 && to.tv_nsec == 0);
	CHECK(rcv(s[1], 1, 0, NULL) == 1);  // the third
	wait(NULL);
	to = (struct timespec){5, 0};
	CHECK(send(s[0], "y", 1, 0) == 1);
	CHECK(rcv(s[1], 1, 0, &to) == 1 && to.tv_sec == 4);  // what is left is written back
	to = (struct timespec){0, 1000000000};
	CHECK(rcv(s[1], 1, 0, &to) == -1 && errno == EINVAL);
	CHECK(rcv(-1, 1, 0, NULL) == -1 && errno == EBADF);
	CHECK(rcv(1000, 1, 0, NULL) == -1 && errno == EBADF);
	int p[2];
	CHECK(pipe(p) == 0);
	CHECK(rcv(p[0], 1, 0, NULL) == -1 && errno == ENOTSOCK);
	CHECK(sendmmsg(p[1], m, 1, 0) == -1 && errno == ENOTSOCK);
	// partial: the second message cannot go (bad fd in SCM_RIGHTS), the first counts
	setup();
	iov[0].iov_len = iov[1].iov_len = 1;
	char c[CMSG_SPACE(sizeof(int))] = {0};
	m[1].msg_hdr.msg_control = c;
	m[1].msg_hdr.msg_controllen = sizeof c;
	struct cmsghdr *h = CMSG_FIRSTHDR(&m[1].msg_hdr);
	h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
	int bad = 999;
	memcpy(CMSG_DATA(h), &bad, sizeof bad);
	CHECK(sendmmsg(s[0], m, 2, 0) == 1);
	CHECK(sendmmsg(s[0], m + 1, 1, 0) == -1 && errno == EBADF);
	CHECK(sendmmsg(s[0], m, 0, 0) == 0);
	puts("mmsg ok");
	return 0;
}
