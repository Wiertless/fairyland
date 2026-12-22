// NETLINK_KOBJECT_UEVENT: a child writes the brightness; listeners on the kernel group (raw), libudev-zero's group 4
// and the udev group (libudev header) get the change the way libudev reads it. A fork child's inherited socket gets
// it too, writing the same value sends nothing, and closed sockets do not use up the server's slots.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("uevent: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)
#define BL "/sys/class/backlight/apple-panel/brightness"
struct snl { uint16_t fam, pad; uint32_t pid, groups; };

static int monitor(unsigned groups) {
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, 15), one = 1;
	struct snl a = {.fam = AF_NETLINK, .groups = groups};
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || setsockopt(s, SOL_SOCKET, SO_PASSCRED, &one, sizeof one)) return -1;
	return s;
}

static int set_bl(int v) {  // from another process
	pid_t p = fork();
	if (!p) {
		FILE *f = fopen(BL, "w");
		_exit(!f || fprintf(f, "%d\n", v) < 0 || fclose(f));
	}
	int st;
	return p < 0 || waitpid(p, &st, 0) != p || st;
}

static int has(const char *b, size_t n, const char *prop) {  // NUL separated
	for (const char *p = b; p < b + n; p += strlen(p) + 1)
		if (!strcmp(p, prop)) return 1;
	return 0;
}

// One event on s, as eudev's and libudev-zero's udev_monitor_receive_device take it.
static int event(int s, unsigned group) {
	struct pollfd pf = {s, POLLIN, 0};
	CHECK(poll(&pf, 1, 3000) == 1);
	ssize_t size = recv(s, NULL, 0, MSG_PEEK | MSG_TRUNC);
	CHECK(size >= 32 && size < 4096);
	char b[4096] = {0}, ctl[CMSG_SPACE(sizeof(struct ucred))];
	struct snl from = {0};
	struct iovec v = {b, (size_t)size};
	struct msghdr m = {.msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &v, .msg_iovlen = 1, .msg_control = ctl,
	                   .msg_controllen = sizeof ctl};
	CHECK(recvmsg(s, &m, 0) == size && !(m.msg_flags & MSG_TRUNC));
	CHECK(from.fam == AF_NETLINK && !from.pid && from.groups == group);
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS);
	CHECK(!((struct ucred *)CMSG_DATA(c))->uid);
	const char *p;
	size_t n;
	if (group == 2) {
		uint32_t h[8];  // magic, header size, properties offset, length, subsystem hash, devtype hash, bloom
		CHECK(!memcmp(b, "libudev", 8));
		memcpy(h, b + 8, sizeof h);
		CHECK(h[0] == htonl(0xfeedcafe) && h[1] == 40 && h[2] == 40 && h[2] + h[3] == (size_t)size && h[4] && !h[5]);
		p = b + h[2], n = h[3];
	} else {
		CHECK(!strncmp(b, "change@/devices/", 16));
		p = b + strlen(b) + 1, n = (size_t)size - strlen(b) - 1;
	}
	CHECK(has(p, n, "ACTION=change") && has(p, n, "SUBSYSTEM=backlight") && has(p, n, "SOURCE=sysfs"));
	CHECK(has(p, n, "DEVPATH=/devices/platform/fairyland-backlight/backlight/apple-panel"));
	return 0;
}

int main(void) {
	for (int i = 0; i < 600; i++) {  // more than the server holds at once
		int s = monitor(1);
		CHECK(s >= 0);
		close(s);
	}
	int k = monitor(1), z = monitor(4), u = monitor(2), none = monitor(0);
	CHECK(k >= 0 && z >= 0 && u >= 0 && none >= 0);
	int cur = 0;
	FILE *f = fopen(BL, "r");
	CHECK(f && fscanf(f, "%d", &cur) == 1);
	fclose(f);
	int v = cur == 100 ? 101 : 100;

	CHECK(!set_bl(v));
	CHECK(!event(k, 1) && !event(z, 1) && !event(u, 2));
	char c;
	CHECK(recv(none, &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);

	CHECK(!set_bl(v));  // no change, no event
	struct pollfd pf = {k, POLLIN, 0};
	CHECK(!poll(&pf, 1, 500));

	pid_t p = fork();  // the inherited socket
	CHECK(p >= 0);
	if (!p) _exit(event(k, 1));
	usleep(100000);
	CHECK(!set_bl(cur));
	int st;
	CHECK(waitpid(p, &st, 0) == p && !st);
	puts("uevent ok");
	return 0;
}
