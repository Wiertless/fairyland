// The FIOASYNC / F_SETOWN calls nginx's master makes on its channel to each worker before forking it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); return 1; } } while (0)

int main(void) {
	int sv[2], on = 1;
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
	CHECK(!ioctl(sv[0], FIOASYNC, &on));
	CHECK(!fcntl(sv[0], F_SETOWN, getpid()));
	CHECK(write(sv[0], "x", 1) == 1);
	puts("fasync ok");
	return 0;
}
