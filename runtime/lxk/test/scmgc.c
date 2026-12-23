// A host program (no lxk): how often does Darwin break a unix socket that is sent to another holder with SCM_RIGHTS
// while the sender has closed its own copy, and does an open copy elsewhere prevent it? (runtime/lxk/kernel.c, "sockets
// on their way"). Prints one line; exit 1 only if sockets break although a copy is open.
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static _Atomic int stop;
static void *churn(void *a) {
	(void)a;
	while (!stop) {
		int s[2];
		if (!socketpair(AF_UNIX, SOCK_STREAM, 0, s)) close(s[0]), close(s[1]);
	}
	return NULL;
}

static int broken(int keep) {  // -> 1 if the socket arrived at end of file
	int c[2], s[2], copy = -1, got = -1;
	char b = 0;
	struct iovec v = {&b, 1};
	union { struct cmsghdr h; char c[CMSG_SPACE(sizeof(int))]; } u;
	struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = sizeof u.c};
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, c) || socketpair(AF_UNIX, SOCK_STREAM, 0, s)) return 0;
	u.h.cmsg_level = SOL_SOCKET, u.h.cmsg_type = SCM_RIGHTS, u.h.cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(&u.h), &s[1], sizeof(int));
	if (keep) copy = dup(s[1]);
	sendmsg(c[0], &m, 0);
	close(s[1]);
	usleep(200);
	m = (struct msghdr){.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.c, .msg_controllen = sizeof u.c};
	if (recvmsg(c[1], &m, 0) == 1 && m.msg_controllen) memcpy(&got, CMSG_DATA(&u.h), sizeof got);
	int bad = got < 0;
	if (!bad) {
		signed char x = 5;
		fcntl(s[0], F_SETNOSIGPIPE, 1);
		bad = write(s[0], &x, 1) != 1;
		x = 0;
		fcntl(got, F_SETFL, O_NONBLOCK);
		bad |= read(got, &x, 1) != 1 || x != 5;
	}
	close(got), close(s[0]), close(c[0]), close(c[1]);
	if (copy >= 0) close(copy);
	return bad;
}

int main(void) {
	pthread_t t[2];
	int n = 2000, bad[2] = {0};
	for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, churn, NULL);
	for (int i = 0; i < n; i++) bad[0] += broken(0), bad[1] += broken(1);
	stop = 1;
	for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
	printf("scmgc: %d of %d sockets broken on their way, %d with a copy kept open\n", bad[0], n, bad[1]);
	return bad[1] != 0;
}
