// /proc for processes: a forked child names itself (prctl) and sleeps; the parent finds both pids in the /proc
// listing, parses /proc/CHILD/stat (comm, ppid), reads its cmdline and comm (also relative to an open /proc/CHILD
// directory, as htop does), and checks the self links, its own fd directory and /proc/stat. Prints "procfs ok".
// Also: the argv and envp strings lie ascending and contiguous, as on Linux (libuv's process title relies on it).
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail(const char *w) { printf("procfs FAIL %s (errno %d)\n", w, errno); fflush(stdout); return 1; }

static ssize_t slurp(const char *path, char *buf, size_t cap) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n >= 0) buf[n] = 0;
	return n;
}

extern char **environ;

int main(int argc, char **argv) {
	for (int i = 1; i < argc; i++)
		if (argv[i] != argv[i - 1] + strlen(argv[i - 1]) + 1) return fail("argv strings not contiguous");
	if (environ[0] && environ[0] != argv[argc - 1] + strlen(argv[argc - 1]) + 1) return fail("envp not after argv");
	int sp[2];
	char x, p[64], b[4096], t[256];
	if (pipe(sp)) return fail("pipe");
	pid_t c = fork();
	if (c < 0) return fail("fork");
	if (!c) {
		prctl(PR_SET_NAME, "procfs-kid-long-name");  // 15 characters stay
		write(sp[1], "x", 1);
		for (;;) pause();
	}
	if (read(sp[0], &x, 1) != 1) return fail("sync");
	pid_t me = getpid();

	DIR *d = opendir("/proc");
	if (!d) return fail("opendir /proc");
	int seen_me = 0, seen_c = 0, seen_self = 0;
	for (struct dirent *e; (e = readdir(d));) {
		int v = 0;
		sscanf(e->d_name, "%d", &v);
		seen_me |= v == me && e->d_type == DT_DIR;
		seen_c |= v == c;
		seen_self |= !strcmp(e->d_name, "self") && e->d_type == DT_LNK;
	}
	closedir(d);
	if (!seen_me || !seen_c || !seen_self) return fail("listing");

	struct stat st;
	snprintf(p, sizeof p, "/proc/%d", c);
	if (stat(p, &st) || !S_ISDIR(st.st_mode) || st.st_uid) return fail("stat /proc/CHILD");
	snprintf(p, sizeof p, "/proc/%d/stat", c);
	if (slurp(p, b, sizeof b) <= 0) return fail("read stat");
	int pid = 0, ppid = 0, nf = 0;
	char comm[64] = "", state = 0;
	if (sscanf(b, "%d (%63[^)]) %c %d", &pid, comm, &state, &ppid) != 4 || pid != c || ppid != me ||
	    strcmp(comm, "procfs-kid-long"))
		return printf("procfs FAIL stat: %s\n", b), 1;
	for (char *s = strrchr(b, ')'); s && *s; s++) nf += *s == ' ';
	if (nf != 50) return printf("procfs FAIL stat has %d fields after comm: %s\n", nf, b), 1;  // 52 in all

	snprintf(p, sizeof p, "/proc/%d/cmdline", c);
	ssize_t n = slurp(p, b, sizeof b);
	if (n <= 0 || strcmp(b, argv[0]) || b[n - 1]) return fail("cmdline");  // the parent's, copied at fork

	snprintf(p, sizeof p, "/proc/%d", c);
	int dfd = open(p, O_RDONLY | O_DIRECTORY);
	int cfd = dfd < 0 ? -1 : openat(dfd, "comm", O_RDONLY);
	if (cfd < 0 || (n = read(cfd, b, sizeof b - 1)) <= 0) return fail("openat comm");
	b[n] = 0;
	if (strcmp(b, "procfs-kid-long\n")) return fail("comm");
	if (fstat(dfd, &st) || !S_ISDIR(st.st_mode)) return fail("fstat /proc/CHILD");
	close(cfd);
	close(dfd);

	n = readlink("/proc/self/exe", t, sizeof t - 1);
	if (n <= 0 || (t[n] = 0, strcmp(t, "/opt/lxtest/procfs"))) return fail("readlink /proc/self/exe");
	n = readlink("/proc/self", t, sizeof t - 1);
	if (n <= 0 || (t[n] = 0, atoi(t) != me)) return fail("readlink /proc/self");
	if (slurp("/proc/self/status", b, sizeof b) <= 0) return fail("status");
	snprintf(p, sizeof p, "\nPid:\t%d\n", me);
	if (!strstr(b, p) || !strstr(b, "Name:\tprocfs\n")) return printf("procfs FAIL status: %s\n", b), 1;
	char name[16] = "";
	prctl(PR_GET_NAME, name);
	if (strcmp(name, "procfs")) return fail("PR_GET_NAME");

	int f = open("/etc/passwd", O_RDONLY);
	snprintf(p, sizeof p, "%d", f);
	int fd_listed = 0;
	d = opendir("/proc/self/fd");
	for (struct dirent *e; d && (e = readdir(d));) fd_listed |= !strcmp(e->d_name, p);
	if (d) closedir(d);
	snprintf(p, sizeof p, "/proc/self/fd/%d", f);
	n = readlink(p, t, sizeof t - 1);
	if (!fd_listed || n <= 0 || (t[n] = 0, strcmp(t, "/etc/passwd"))) return fail("/proc/self/fd");
	close(f);

	if (slurp("/proc/stat", b, sizeof b) <= 0 || strncmp(b, "cpu ", 4) || !strstr(b, "\nbtime ")) return fail("/proc/stat");

	kill(c, SIGKILL);
	int ws;
	if (waitpid(c, &ws, 0) != c || !WIFSIGNALED(ws)) return fail("wait");
	snprintf(p, sizeof p, "/proc/%d", c);
	if (!stat(p, &st)) return fail("child still in /proc");
	puts("procfs ok");
	return 0;
}
