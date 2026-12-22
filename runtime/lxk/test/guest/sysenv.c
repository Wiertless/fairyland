// What the Phosh stack reads besides its own files: device nodes with Linux numbers, /dev/fd, /proc/self/{maps,
// fdinfo,ns,oom_score_adj,uid_map}, /proc/sys ids, machine-id.
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("sysenv: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)

static char b[65536];
static ssize_t slurp(const char *p) {
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	b[n > 0 ? n : 0] = 0;
	return n;
}

int main(void) {
	const struct { const char *p; unsigned mj, mn; } dev[] = {{"/dev/null", 1, 3}, {"/dev/zero", 1, 5}, {"/dev/random", 1, 8},
	                                                          {"/dev/urandom", 1, 9}, {"/dev/tty", 5, 0}, {"/dev/ptmx", 5, 2}};
	struct stat st, st2;
	for (int i = 0; i < 5 + !getenv("LXTEST_LINUX"); i++) {
		CHECK(!stat(dev[i].p, &st));
		if (!S_ISCHR(st.st_mode) || major(st.st_rdev) != dev[i].mj || minor(st.st_rdev) != dev[i].mn)
			return printf("sysenv: FAIL %s mode %o %u:%u\n", dev[i].p, st.st_mode, major(st.st_rdev), minor(st.st_rdev)), 1;
	}
	int fd = open("/dev/../dev/null", O_RDWR);
	CHECK(fd >= 0 && !fstat(fd, &st) && S_ISCHR(st.st_mode) && st.st_rdev == makedev(1, 3));
	char p[64], t[256];
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	ssize_t n = readlink(p, t, sizeof t - 1);
	CHECK(n == 9 && !memcmp(t, "/dev/null", 9));
	close(fd);

	FILE *f = tmpfile();
	CHECK(f && write(fileno(f), "hello", 5) == 5);
	CHECK(!fcntl(fileno(f), F_SETFD, FD_CLOEXEC));
	snprintf(p, sizeof p, "/proc/self/fdinfo/%d", fileno(f));
	long pos = -1;
	unsigned long fl = 0;
	CHECK(slurp(p) > 0 && sscanf(b, "pos: %ld flags: %lo", &pos, &fl) == 2 && pos == 5 && strstr(b, "\nmnt_id:"));
	CHECK((fl & 3) == O_RDWR && (fl & O_CLOEXEC));
	CHECK(slurp("/proc/self/fdinfo/999") == -1 && errno == ENOENT);
	snprintf(p, sizeof p, "/dev/fd/%d", fileno(f));
	CHECK(!stat(p, &st) && !fstat(fileno(f), &st2) && st.st_ino == st2.st_ino);

	CHECK(slurp("/proc/self/maps") > 0);
	unsigned long lo, hi, me = (unsigned long)(void *)&main;
	int found = 0;
	for (char *l = b; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : l)
		if (sscanf(l, "%lx-%lx", &lo, &hi) == 2 && me >= lo && me < hi) found = 1;
	CHECK(found);

	n = readlink("/proc/self/ns/user", t, sizeof t - 1);
	CHECK(n > 7 && !strncmp(t, "user:[", 6));
	CHECK(!stat("/proc/self/ns/mnt", &st) && !stat("/proc/self/ns/pid", &st2) && st.st_ino != st2.st_ino);
	CHECK(readlink("/proc/self/ns/none", t, sizeof t) == -1 && errno == ENOENT);
	CHECK(slurp("/proc/self/uid_map") > 0 && slurp("/proc/self/setgroups") > 0 && slurp("/proc/cmdline") >= 0);
	fd = open("/proc/self/oom_score_adj", O_WRONLY);
	CHECK(fd >= 0 && write(fd, "1000", 4) == 4);  // dbus-daemon writes it; raising is always allowed
	close(fd);

	struct utsname u;
	CHECK(!uname(&u) && slurp("/proc/sys/kernel/hostname") > 0 && !strncmp(b, u.nodename, strlen(u.nodename)));
	CHECK(slurp("/proc/sys/kernel/cap_last_cap") > 0 && atoi(b) >= 36);
	CHECK(slurp("/proc/sys/kernel/random/boot_id") == 37 && b[8] == '-');
	char boot[40];
	strcpy(boot, b);
	int ws;
	pid_t c = fork();
	if (!c) _exit(slurp("/proc/sys/kernel/random/boot_id") != 37 || strcmp(b, boot));
	CHECK(c > 0 && waitpid(c, &ws, 0) == c && ws == 0);
	CHECK(slurp("/etc/machine-id") >= 32);
	for (int i = 0; i < 32; i++) CHECK(isxdigit((unsigned char)b[i]));
	puts("sysenv ok");
	return 0;
}
