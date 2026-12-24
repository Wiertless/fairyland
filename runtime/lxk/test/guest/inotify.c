// inotify on a directory (glib GFileMonitor, config reloads): create, modify, rename, delete a file; poll-driven
// reads; rm_watch gives IN_IGNORED. Prints "inotify ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#define FAIL(...) do { printf("inotify FAIL: " __VA_ARGS__); printf("\n"); return 1; } while (0)

static int fd, wd;
// Reads events (polling up to 3 s) until one with `mask` for `name` shows up; 0 when found.
static int await(uint32_t mask, const char *name) {
	char buf[4096] __attribute__((aligned(8)));
	for (int tries = 0; tries < 30; tries++) {
		struct pollfd p = {fd, POLLIN, 0};
		if (poll(&p, 1, 100) < 0) return -1;
		if (!(p.revents & POLLIN)) continue;
		ssize_t n = read(fd, buf, sizeof buf);
		if (n <= 0) return -1;
		for (char *q = buf; q < buf + n;) {
			struct inotify_event *e = (struct inotify_event *)q;
			if (e->wd == wd && (e->mask & mask) && (!name || (e->len && !strcmp(e->name, name)))) return 0;
			q += sizeof *e + e->len;
		}
	}
	return -1;
}

int main(void) {
	const char *d = "/tmp/inotify-t";
	mkdir(d, 0755);
	unlink("/tmp/inotify-t/f"); unlink("/tmp/inotify-t/g"); unlink("/tmp/inotify-t/p"); unlink("/tmp/inotify-t/q");
	// FIFOs in the folder, before and after: nobody waits for a writer, and the watch is not their reader
	if (mkfifo("/tmp/inotify-t/p", 0600)) FAIL("mkfifo");
	fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (fd < 0) FAIL("init1 errno %d", errno);
	char b[64];
	if (read(fd, b, sizeof b) != -1 || errno != EAGAIN) FAIL("empty read not EAGAIN");
	wd = inotify_add_watch(fd, d, IN_CREATE | IN_MODIFY | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO);
	if (wd < 1) FAIL("add_watch %d errno %d", wd, errno);
	if (inotify_add_watch(fd, d, IN_MODIFY | IN_MASK_ADD) != wd) FAIL("same path, other wd");
	if (inotify_add_watch(fd, "/etc/passwd", IN_ONLYDIR | IN_MODIFY) != -1 || errno != ENOTDIR) FAIL("ONLYDIR");
	int f = open("/tmp/inotify-t/f", O_CREAT | O_WRONLY, 0644);
	if (f < 0 || await(IN_CREATE, "f")) FAIL("IN_CREATE");
	if (write(f, "x", 1) != 1 || await(IN_MODIFY, "f")) FAIL("IN_MODIFY");
	close(f);
	if (rename("/tmp/inotify-t/f", "/tmp/inotify-t/g") || await(IN_MOVED_TO, "g")) FAIL("IN_MOVED_TO");
	if (unlink("/tmp/inotify-t/g") || await(IN_DELETE, "g")) FAIL("IN_DELETE");
	if (mkfifo("/tmp/inotify-t/q", 0600) || await(IN_CREATE, "q")) FAIL("IN_CREATE of a FIFO");
	for (int i = 0; i < 2; i++)
		if (open(i ? "/tmp/inotify-t/q" : "/tmp/inotify-t/p", O_WRONLY | O_NONBLOCK) != -1 || errno != ENXIO) FAIL("FIFO %d has a reader", i);
	unlink("/tmp/inotify-t/p"); unlink("/tmp/inotify-t/q");
	if (await(IN_DELETE, "q")) FAIL("IN_DELETE of a FIFO");
	if (read(fd, b, 4) != -1 || (errno != EINVAL && errno != EAGAIN)) FAIL("short read");
	if (inotify_rm_watch(fd, wd) || await(IN_IGNORED, NULL)) FAIL("rm_watch");
	if (inotify_rm_watch(fd, wd) != -1 || errno != EINVAL) FAIL("rm again");
	close(fd);
	rmdir(d);
	printf("inotify ok\n");
	return 0;
}
