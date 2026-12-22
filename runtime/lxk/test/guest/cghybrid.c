// Hybrid/legacy cgroup setup as OpenRC and elogind do it: tmpfs stacked on /sys/fs/cgroup, then a v1 hierarchy
// mounted with "none,name=elogind"; processes show up in /proc/PID/cgroup as "1:name=elogind:/x" and in
// elogind/x/cgroup.procs + tasks. Everything is unmounted again at the end (the unified mount comes back).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("cghybrid: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)

static int slurp(const char *path, char *buf, size_t cap) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n < 0) return -1;
	buf[n] = 0;
	return (int)n;
}

int main(void) {
	char b[4096], p[128];
	struct statfs sfs;
	const char *cg = "/sys/fs/cgroup", *el = "/sys/fs/cgroup/elogind";

	CHECK(statfs(cg, &sfs) == 0 && (unsigned long)sfs.f_type == 0x63677270);
	CHECK(slurp("/sys/fs/cgroup/cgroup.controllers", b, sizeof b) >= 0);
	CHECK(access("/sys/fs/cgroup/cgroup.max.depth", R_OK) == 0 && access("/sys/fs/cgroup/cgroup.stat", R_OK) == 0);

	CHECK(mount("tmpfs", cg, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0755") == 0);
	CHECK(statfs(cg, &sfs) == 0 && (unsigned long)sfs.f_type == 0x01021994);
	CHECK(mkdir(el, 0755) == 0);
	CHECK(mount("cgroup", el, "cgroup", MS_NOSUID | MS_NODEV | MS_NOEXEC, "none,name=elogind") == 0);
	CHECK(statfs(el, &sfs) == 0 && (unsigned long)sfs.f_type == 0x27e0eb);
	CHECK(slurp("/proc/self/mountinfo", b, sizeof b) > 0 && strstr(b, " - cgroup cgroup ") && strstr(b, "name=elogind"));
	CHECK(slurp("/sys/fs/cgroup/elogind/cgroup.procs", b, sizeof b) >= 0);
	CHECK(access("/sys/fs/cgroup/elogind/release_agent", W_OK) == 0);
	CHECK(access("/sys/fs/cgroup/elogind/notify_on_release", R_OK) == 0);
	// a v1 mount needs name=
	CHECK(mount("cgroup", "/tmp", "cgroup", 0, "cpu") == -1 && errno == EINVAL);

	CHECK(mkdir("/sys/fs/cgroup/elogind/user", 0755) == 0);
	CHECK(mkdir("/sys/fs/cgroup/elogind/user", 0755) == -1 && errno == EEXIST);
	CHECK(access("/sys/fs/cgroup/elogind/user/tasks", R_OK) == 0);

	int sp[2];
	CHECK(pipe(sp) == 0);
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) { char x = 'x'; (void)!write(sp[1], &x, 1); pause(); _exit(0); }
	char x;
	CHECK(read(sp[0], &x, 1) == 1);

	int fd = open("/sys/fs/cgroup/elogind/user/tasks", O_WRONLY);
	CHECK(fd >= 0);
	int l = snprintf(p, sizeof p, "%d\n", c);
	CHECK(write(fd, p, l) == l);
	close(fd);
	snprintf(p, sizeof p, "/proc/%d/cgroup", c);
	CHECK(slurp(p, b, sizeof b) > 0 && !strcmp(b, "1:name=elogind:/user\n0::/user\n"));
	CHECK(slurp("/sys/fs/cgroup/elogind/user/cgroup.procs", b, sizeof b) > 0);
	snprintf(p, sizeof p, "%d\n", c);
	CHECK(strstr(b, p) != NULL);
	CHECK(slurp("/proc/self/cgroup", b, sizeof b) > 0 && !strcmp(b, "1:name=elogind:/\n0::/\n"));
	CHECK(rmdir("/sys/fs/cgroup/elogind/user") == -1 && errno == EBUSY);

	kill(c, SIGKILL);
	int ws;
	CHECK(waitpid(c, &ws, 0) == c);
	for (int i = 0; i < 50; i++) {  // exit is seen by the kernel server asynchronously
		if (rmdir("/sys/fs/cgroup/elogind/user") == 0) break;
		usleep(100000);
	}
	CHECK(access("/sys/fs/cgroup/elogind/user", F_OK) == -1);

	// unmount in stack order; the unified cgroup2 mount is visible again
	CHECK(umount2(cg, 0) == -1 && errno == EBUSY);  // elogind mount sits on top of it
	CHECK(umount2(el, 0) == 0);
	CHECK(rmdir(el) == 0);
	CHECK(umount2(cg, 0) == 0);
	CHECK(statfs(cg, &sfs) == 0 && (unsigned long)sfs.f_type == 0x63677270);
	CHECK(slurp("/proc/self/cgroup", b, sizeof b) > 0 && !strcmp(b, "0::/\n"));
	puts("cghybrid ok");
	return 0;
}
