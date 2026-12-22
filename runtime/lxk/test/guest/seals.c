// lxk guest test: memfd seals are kept and enforced, across processes too; pipe sizes.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <string.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)

static int memfd(unsigned fl) { return (int)syscall(SYS_memfd_create, "t", fl); }

int main(void) {
	alarm(30);
	int m = memfd(0);
	CHECK(m >= 0 && fcntl(m, F_GET_SEALS) == F_SEAL_SEAL);
	CHECK(fcntl(m, F_ADD_SEALS, F_SEAL_WRITE) == -1 && errno == EPERM);
	close(m);
	m = memfd(2 /* MFD_ALLOW_SEALING */);
	CHECK(m >= 0 && fcntl(m, F_GET_SEALS) == 0);
	CHECK(write(m, "0123456789", 10) == 10);
	CHECK(fcntl(m, F_ADD_SEALS, 0x1000) == -1 && errno == EINVAL);
	CHECK(fcntl(m, F_ADD_SEALS, F_SEAL_SHRINK) == 0 && fcntl(m, F_GET_SEALS) == F_SEAL_SHRINK);
	CHECK(ftruncate(m, 5) == -1 && errno == EPERM);
	CHECK(ftruncate(m, 10) == 0 && ftruncate(m, 20) == 0);
	CHECK(fcntl(m, F_ADD_SEALS, F_SEAL_GROW) == 0);
	CHECK(ftruncate(m, 30) == -1 && errno == EPERM);
	CHECK(pwrite(m, "x", 1, 20) == -1 && errno == EPERM);
	CHECK(syscall(SYS_fallocate, m, 0, 0, 40) == -1 && errno == EPERM);
	CHECK(pwrite(m, "x", 1, 3) == 1);
	// a writable shared mapping keeps F_SEAL_WRITE away
	char *p = mmap(0, 20, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
	CHECK(p != MAP_FAILED);
	CHECK(fcntl(m, F_ADD_SEALS, F_SEAL_WRITE) == -1 && errno == EBUSY);
	CHECK(munmap(p, 20) == 0);
	CHECK(fcntl(m, F_ADD_SEALS, F_SEAL_WRITE) == 0);
	CHECK(write(m, "y", 1) == -1 && errno == EPERM);
	struct iovec iv = {"y", 1};
	CHECK(pwritev(m, &iv, 1, 0) == -1 && errno == EPERM);
	CHECK(mmap(0, 20, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0) == MAP_FAILED && errno == EPERM);
	p = mmap(0, 20, PROT_READ, MAP_SHARED, m, 0);
	CHECK(p != MAP_FAILED && p[3] == 'x');
	p = mmap(0, 20, PROT_READ | PROT_WRITE, MAP_PRIVATE, m, 0);
	CHECK(p != MAP_FAILED);
	p[0] = 'p';
	// the seals go with the file, not the fd: another process that gets it sees them
	int sv[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	int n = memfd(2);
	CHECK(n >= 0 && ftruncate(n, 8) == 0);
	int pid = fork();
	if (!pid) {
		char c[CMSG_SPACE(sizeof(int))], b;
		struct iovec i = {&b, 1};
		struct msghdr h = {.msg_iov = &i, .msg_iovlen = 1, .msg_control = c, .msg_controllen = sizeof c};
		close(n);
		CHECK(recvmsg(sv[1], &h, 0) == 1);
		int got;
		memcpy(&got, CMSG_DATA(CMSG_FIRSTHDR(&h)), sizeof got);
		CHECK(fcntl(got, F_GET_SEALS) == F_SEAL_SHRINK);
		CHECK(ftruncate(got, 0) == -1 && errno == EPERM);
		CHECK(fcntl(got, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SEAL) == 0);
		_exit(0);
	}
	CHECK(fcntl(n, F_ADD_SEALS, F_SEAL_SHRINK) == 0);
	char c[CMSG_SPACE(sizeof(int))] = {0}, b = 0;
	struct iovec i = {&b, 1};
	struct msghdr h = {.msg_iov = &i, .msg_iovlen = 1, .msg_control = c, .msg_controllen = sizeof c};
	struct cmsghdr *cm = CMSG_FIRSTHDR(&h);
	cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(cm), &n, sizeof n);
	CHECK(sendmsg(sv[0], &h, 0) == 1);
	int st;
	CHECK(waitpid(pid, &st, 0) == pid && st == 0);
	CHECK(fcntl(n, F_GET_SEALS) == (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL));
	CHECK(fcntl(n, F_ADD_SEALS, F_SEAL_WRITE) == -1 && errno == EPERM);
	// an ordinary file has no seals
	int f = open("/etc/passwd", O_RDONLY);
	CHECK(f >= 0 && fcntl(f, F_GET_SEALS) == -1 && errno == EINVAL);

	int pp[2];
	CHECK(pipe(pp) == 0);
	CHECK(fcntl(pp[0], F_GETPIPE_SZ) == 65536);
	CHECK(fcntl(pp[1], F_SETPIPE_SZ, 20000) >= 20000 && fcntl(pp[1], F_GETPIPE_SZ) >= 20000);
	CHECK(fcntl(f, F_GETPIPE_SZ) == -1 && errno == EBADF);
	puts("seals ok");
	return 0;
}
