// mount(2), umount2(2), /proc/mounts, /proc/self/mountinfo, /proc/cgroups, /proc/PID/cgroup,
// and unified cgroup v2 (mkdir, cgroup.procs, cgroup.events + inotify, cgroup.kill, rmdir).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif

#define CHECK(c) do { if (!(c)) { printf("cgroup: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)

static int slurp(const char *path, char *buf, size_t cap) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n < 0) return -1;
	buf[n] = 0;
	return (int)n;
}

static int write_str(const char *path, const char *s) {
	int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	size_t l = strlen(s);
	ssize_t k = write(fd, s, l);
	int e = errno;
	close(fd);
	errno = e;
	return k == (ssize_t)l ? 0 : -1;
}

static int wait_event(int ino, const char *evpath, const char *want) {
	char buf[4096];
	for (int i = 0; i < 40; i++) {
		if (slurp(evpath, buf, sizeof buf) > 0 && strstr(buf, want)) {
			// Verify inotify also delivers an event (non-fatal if already drained).
			struct pollfd pf = {ino, POLLIN, 0};
			if (poll(&pf, 1, 200) > 0) (void)!read(ino, buf, sizeof buf);
			return 1;
		}
		struct pollfd pf = {ino, POLLIN, 0};
		if (poll(&pf, 1, 100) > 0) (void)!read(ino, buf, sizeof buf);
	}
	return 0;
}

int main(void) {
	char b[4096];
	struct statfs sfs;
	struct stat s1, s2;

	// /proc/mounts, /proc/self/mountinfo, /proc/cgroups, /proc/self/cgroup, /proc/1/cgroup
	CHECK(slurp("/proc/mounts", b, sizeof b) > 0);
	CHECK(strstr(b, "/dev/vda1 / ext4 ") != NULL);
	CHECK(strstr(b, " /sys/fs/cgroup cgroup2 ") != NULL);
	CHECK(slurp("/proc/self/mountinfo", b, sizeof b) > 0);
	CHECK(strstr(b, " / / ") && strstr(b, " - ext4 /dev/vda1 "));
	CHECK(strstr(b, " /sys/fs/cgroup ") && strstr(b, " - cgroup2 cgroup2 "));
	CHECK(slurp("/proc/cgroups", b, sizeof b) > 0);
	CHECK(strstr(b, "#subsys_name") != NULL);
	CHECK(slurp("/proc/self/cgroup", b, sizeof b) > 0 && !strcmp(b, "0::/\n"));
	CHECK(slurp("/proc/1/cgroup", b, sizeof b) > 0 && !strcmp(b, "0::/\n"));

	// statfs & mount point detection (st_dev differs from parent)
	CHECK(statfs("/sys/fs/cgroup", &sfs) == 0 && (unsigned long)sfs.f_type == CGROUP2_SUPER_MAGIC);
	CHECK(stat("/sys/fs/cgroup", &s1) == 0 && stat("/sys/fs", &s2) == 0 && s1.st_dev != s2.st_dev);

	// mount/umount2 tmpfs
	const char *mp = "/tmp/cg-test-mnt";
	rmdir(mp);
	CHECK(mkdir(mp, 0755) == 0);
	CHECK(mount("tmpfs", mp, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") == 0);
	CHECK(statfs(mp, &sfs) == 0 && (unsigned long)sfs.f_type == TMPFS_MAGIC);
	CHECK(stat(mp, &s1) == 0 && stat("/tmp", &s2) == 0 && s1.st_dev != s2.st_dev);
	CHECK(slurp("/proc/mounts", b, sizeof b) > 0 && strstr(b, " /tmp/cg-test-mnt tmpfs ") != NULL);
	CHECK(slurp("/proc/self/mountinfo", b, sizeof b) > 0 && strstr(b, " /tmp/cg-test-mnt ") != NULL);
	CHECK(umount2(mp, 0) == 0);
	CHECK(slurp("/proc/mounts", b, sizeof b) > 0 && strstr(b, " /tmp/cg-test-mnt ") == NULL);
	rmdir(mp);

	// unsupported fstype -> ENODEV; non-root mount -> EPERM
	CHECK(mount("x", "/tmp", "nonexistent", 0, NULL) == -1 && errno == ENODEV);
	pid_t np = fork();
	CHECK(np >= 0);
	if (!np) {
		if (setuid(1000)) _exit(10);
		if (mount("tmpfs", "/tmp", "tmpfs", 0, NULL) != -1 || errno != EPERM) _exit(11);
		_exit(0);
	}
	int ws;
	CHECK(waitpid(np, &ws, 0) == np && WIFEXITED(ws) && WEXITSTATUS(ws) == 0);

	// cgroup v2 directory lifecycle + inotify on cgroup.events
	const char *cg = "/sys/fs/cgroup/testcg";
	const char *sub = "/sys/fs/cgroup/testcg/sub";
	const char *ev = "/sys/fs/cgroup/testcg/cgroup.events";
	const char *sev = "/sys/fs/cgroup/testcg/sub/cgroup.events";
	const char *sprocs = "/sys/fs/cgroup/testcg/sub/cgroup.procs";
	const char *skill = "/sys/fs/cgroup/testcg/sub/cgroup.kill";
	rmdir(sub); rmdir(cg);
	CHECK(mkdir(cg, 0755) == 0);
	CHECK(mkdir(sub, 0755) == 0);
	CHECK(slurp(ev, b, sizeof b) > 0 && strstr(b, "populated 0\n") != NULL);
	CHECK(slurp(sev, b, sizeof b) > 0 && strstr(b, "populated 0\n") != NULL);
	CHECK(access("/sys/fs/cgroup/testcg/cgroup.controllers", R_OK) == 0);
	CHECK(access("/sys/fs/cgroup/testcg/cgroup.type", R_OK) == 0);

	// control files cannot be unlinked
	CHECK(unlink(ev) == -1 && errno == EPERM);

	int ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	CHECK(ino >= 0);
	int wd = inotify_add_watch(ino, sev, IN_MODIFY);
	CHECK(wd >= 0);
	int wd2 = inotify_add_watch(ino, ev, IN_MODIFY);
	CHECK(wd2 >= 0);

	int sp[2];
	CHECK(pipe(sp) == 0);
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) {
		char x = 'x';
		(void)!write(sp[1], &x, 1);
		pause();
		_exit(0);
	}
	char x;
	CHECK(read(sp[0], &x, 1) == 1);
	close(sp[0]); close(sp[1]);

	char pids[32];
	snprintf(pids, sizeof pids, "%d\n", c);
	CHECK(write_str(sprocs, pids) == 0);
	CHECK(wait_event(ino, sev, "populated 1\n"));
	CHECK(wait_event(ino, ev, "populated 1\n"));

	char ppath[64];
	snprintf(ppath, sizeof ppath, "/proc/%d/cgroup", c);
	CHECK(slurp(ppath, b, sizeof b) > 0 && !strcmp(b, "0::/testcg/sub\n"));
	CHECK(slurp(sprocs, b, sizeof b) > 0);
	snprintf(pids, sizeof pids, "%d\n", c);
	CHECK(strstr(b, pids) != NULL);

	// non-empty cgroup cannot be removed
	CHECK(rmdir(sub) == -1 && errno == EBUSY);
	CHECK(rmdir(cg) == -1 && errno == EBUSY);

	// cgroup.kill terminates child and flips populated back to 0
	CHECK(write_str(skill, "1\n") == 0);
	CHECK(waitpid(c, &ws, 0) == c && WIFSIGNALED(ws) && WTERMSIG(ws) == SIGKILL);
	CHECK(wait_event(ino, sev, "populated 0\n"));
	CHECK(wait_event(ino, ev, "populated 0\n"));

	// Verify we got at least one inotify IN_MODIFY on the watched cgroup.events?
	// (Already polled inside wait_event; re-test cleanly with a fresh wait.)
	close(ino);
	CHECK(rmdir(sub) == 0);
	CHECK(rmdir(cg) == 0);

	// Double-check cgroup.events inotify delivery explicitly on a fresh child.
	CHECK(mkdir(cg, 0755) == 0);
	ino = inotify_init1(IN_CLOEXEC);
	CHECK(ino >= 0);
	CHECK(inotify_add_watch(ino, ev, IN_MODIFY) >= 0);
	c = fork();
	CHECK(c >= 0);
	if (!c) { pause(); _exit(0); }
	snprintf(pids, sizeof pids, "%d\n", c);
	CHECK(write_str("/sys/fs/cgroup/testcg/cgroup.procs", pids) == 0);
	struct pollfd pf = {ino, POLLIN, 0};
	CHECK(poll(&pf, 1, 2000) > 0);
	ssize_t n = read(ino, b, sizeof b);
	CHECK(n >= (ssize_t)sizeof(struct inotify_event));
	struct inotify_event *ie = (struct inotify_event *)b;
	CHECK((ie->mask & IN_MODIFY) != 0);
	kill(c, SIGKILL);
	CHECK(waitpid(c, &ws, 0) == c);
	// Exit should also fire IN_MODIFY when populated drops 1 -> 0.
	CHECK(wait_event(ino, ev, "populated 0\n"));
	close(ino);
	CHECK(rmdir(cg) == 0);

	puts("cgroup ok");
	return 0;
}
