// mount(2), umount2(2), /proc/mounts, /proc/self/mountinfo, /proc/cgroups, /proc/PID/cgroup,
// and unified cgroup v2 (mkdir, cgroup.procs, cgroup.events + inotify, cgroup.kill, rmdir,
// controllers, cgroup.threads, cpu.stat, memory.current, pids.current).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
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

static void *idle(void *arg) { (void)!read(*(int *)arg, &(char){0}, 1); return NULL; }

// cgroup.subtree_control, cgroup.threads, cpu.stat, memory.current, pids.current below cgroup base (this process is
// not in it unless it is the root cgroup)
static int controllers(const char *base, int root) {
	char b[4096], a[256], c[300], p[400], q[400], id[32];
	if (root) {
		snprintf(p, sizeof p, "%s/cgroup.controllers", base);
		CHECK(slurp(p, b, sizeof b) > 0);
		CHECK(strstr(b, "cpuset") && strstr(b, "cpu ") && strstr(b, "io") && strstr(b, "memory") && strstr(b, "pids"));
	}
	snprintf(q, sizeof q, "%s/cgroup.subtree_control", base);
	CHECK(write_str(q, "+cpu +memory +pids\n") == 0);
	CHECK(slurp(q, b, sizeof b) > 0 && strstr(b, "cpu") && strstr(b, "memory pids"));
	snprintf(a, sizeof a, "%s/ctl", base);
	snprintf(c, sizeof c, "%s/sub", a);
	CHECK(mkdir(a, 0755) == 0);
	snprintf(p, sizeof p, "%s/cgroup.controllers", a);
	CHECK(slurp(p, b, sizeof b) > 0 && !strcmp(b, "cpu memory pids\n"));
	snprintf(q, sizeof q, "%s/cgroup.subtree_control", a);
	CHECK(slurp(q, b, sizeof b) == 0);
	CHECK(write_str(q, "+nonsense") == -1 && errno == EINVAL);
	CHECK(write_str(q, "memory") == -1 && errno == EINVAL);
	CHECK(write_str(q, "+io") == -1 && errno == ENOENT);  // not in this cgroup's cgroup.controllers
	CHECK(mkdir(c, 0755) == 0);
	snprintf(p, sizeof p, "%s/memory.current", c);
	CHECK(access(p, F_OK) == -1 && errno == ENOENT);
	CHECK(write_str(q, "+memory +pids -pids +pids") == 0);
	CHECK(slurp(q, b, sizeof b) > 0 && !strcmp(b, "memory pids\n"));
	CHECK(slurp(p, b, sizeof b) > 0 && !strcmp(b, "0\n"));
	snprintf(p, sizeof p, "%s/cgroup.controllers", c);
	CHECK(slurp(p, b, sizeof b) > 0 && !strcmp(b, "memory pids\n"));
	snprintf(p, sizeof p, "%s/cgroup.type", c);
	CHECK(slurp(p, b, sizeof b) > 0 && !strcmp(b, "domain\n"));
	snprintf(p, sizeof p, "%s/cgroup.subtree_control", base);
	CHECK(write_str(p, "-memory") == -1 && errno == EBUSY);  // a child still passes it on

	// a process with two threads
	int rdy[2], gate[2], ws;
	CHECK(!pipe(rdy) && !pipe(gate));
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) {
		pthread_t th;
		close(gate[1]);
		if (pthread_create(&th, NULL, idle, &gate[0])) _exit(1);
		(void)!write(rdy[1], "r", 1);
		pthread_join(th, NULL);
		_exit(0);
	}
	CHECK(read(rdy[0], b, 1) == 1);
	snprintf(id, sizeof id, "%d", k);
	snprintf(p, sizeof p, "%s/cgroup.procs", a);
	CHECK(write_str(p, id) == -1 && errno == EBUSY);  // it hands memory to its children: no processes of its own
	snprintf(p, sizeof p, "%s/cgroup.threads", c);
	CHECK(write_str(p, id) == -1 && errno == EOPNOTSUPP);  // a thread cannot leave its process's domain
	CHECK(write_str(p, "999999999") == -1 && errno == ESRCH);
	snprintf(p, sizeof p, "%s/cgroup.procs", c);
	CHECK(write_str(p, id) == 0);
	snprintf(p, sizeof p, "%s/cgroup.threads", c);
	CHECK(write_str(p, id) == 0);  // already there
	FILE *f = fopen(p, "r");       // stdio (readv in musl)
	int t, n = 0, seen = 0;
	CHECK(f);
	while (fscanf(f, "%d", &t) == 1) { n++; seen |= t == k; }
	fclose(f);
	CHECK(n == 2 && seen);
	snprintf(p, sizeof p, "%s/pids.current", a);  // counts the whole subtree
	CHECK(slurp(p, b, sizeof b) > 0 && !strcmp(b, "2\n"));
	CHECK(write_str(p, "1") == -1);
	snprintf(p, sizeof p, "%s/memory.current", a);
	CHECK(slurp(p, b, sizeof b) > 0 && b[0] >= '0' && b[0] <= '9');
	snprintf(p, sizeof p, "%s/cpu.stat", a);
	unsigned long long us, usr, sys;
	CHECK(slurp(p, b, sizeof b) > 0 && sscanf(b, "usage_usec %llu user_usec %llu system_usec %llu", &us, &usr, &sys) == 3);
	snprintf(p, sizeof p, "%s/cgroup.subtree_control", c);
	CHECK(write_str(p, "+memory") == -1 && errno == EBUSY);  // it holds a process
	close(gate[1]);
	CHECK(waitpid(k, &ws, 0) == k && WIFEXITED(ws) && !WEXITSTATUS(ws));
	close(rdy[0]); close(rdy[1]); close(gate[0]);

	CHECK(write_str(q, "-memory -pids") == 0 && slurp(q, b, sizeof b) == 0);
	snprintf(p, sizeof p, "%s/pids.current", c);
	CHECK(access(p, F_OK) == -1 && errno == ENOENT);
	CHECK(rmdir(c) == 0 && rmdir(a) == 0);
	snprintf(q, sizeof q, "%s/cgroup.subtree_control", base);
	CHECK(write_str(q, "-cpu -memory -pids") == 0);
	return 0;
}

int main(int argc, char **argv) {
	if (argc > 1) return controllers(argv[1], 0);  // on Linux: a delegated cgroup without processes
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
	// on an open directory, as logind mounts /run/user/N: the options say whose it is
	int mfd = open(mp, O_PATH | O_CLOEXEC | O_NOFOLLOW);
	char via[64];
	snprintf(via, sizeof via, "/proc/self/fd/%d", mfd);
	CHECK(mfd >= 0 && mount("tmpfs", via, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0700,uid=1000,gid=1000,size=1m") == 0);
	CHECK(stat(mp, &s1) == 0 && s1.st_uid == 1000 && (s1.st_mode & 07777) == 0700);
	CHECK(slurp("/proc/mounts", b, sizeof b) > 0 && strstr(b, " /tmp/cg-test-mnt tmpfs ") != NULL);
	close(mfd);
	CHECK(umount2(mp, MNT_DETACH) == 0);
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

	if (controllers("/sys/fs/cgroup", 1)) return 1;

	puts("cgroup ok");
	return 0;
}
