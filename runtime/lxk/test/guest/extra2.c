// pidfd_open/send_signal/getfd, waitid(P_PIDFD), openat2 RESOLVE_*, splice, vmsplice, execveat. Valid on Linux too.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); return 1; } } while (0)
#define FAILS(c, e) CHECK((c) == -1 && errno == (e))
#define PIDFD 3  // P_PIDFD

static int po(int pid, int fl) { return (int)syscall(434, pid, fl); }
static long ps(int fd, int sig) { return syscall(424, fd, sig, NULL, 0); }
static int o2(int d, const char *p, uint64_t fl, uint64_t mode, uint64_t res) {
	uint64_t how[3] = {fl, mode, res};
	return (int)syscall(437, d, p, how, sizeof how);
}
static int holds(int fd, char c) {  // fd's file starts with c
	char b = 0;
	int ok = fd >= 0 && read(fd, &b, 1) == 1 && b == c;
	close(fd);
	return ok;
}
static int put(const char *p, const char *s) {
	int f = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	int ok = f >= 0 && write(f, s, strlen(s)) == (ssize_t)strlen(s);
	close(f);
	return ok;
}

static int fdinfo_pid(int fd) {  // -2: not a pidfd
	char p[64], l[128];
	int pid = -2;
	snprintf(p, sizeof p, "/proc/self/fdinfo/%d", fd);
	FILE *f = fopen(p, "r");
	while (f && fgets(l, sizeof l, f)) sscanf(l, "Pid: %d", &pid);
	if (f) fclose(f);
	return pid;
}

static int pidfds(void) {
	siginfo_t si = {0};
	int self = po(getpid(), 0);
	CHECK(self >= 0 && (fcntl(self, F_GETFD) & FD_CLOEXEC));
	CHECK(ps(self, 0) == 0);
	CHECK(fdinfo_pid(self) == getpid() && fdinfo_pid(1) == -2);
	pid_t gone = fork();
	if (!gone) pause();
	int gfd = po(gone, 0);
	CHECK(fdinfo_pid(gfd) == gone && !kill(gone, SIGKILL) && waitpid(gone, 0, 0) == gone && fdinfo_pid(gfd) == -1);
	close(gfd);
	FAILS(waitid(PIDFD, self, &si, WEXITED), ECHILD);
	FAILS(po(getpid(), 1), EINVAL);
	FAILS(po(0, 0), EINVAL);
	FAILS(po(999999, 0), ESRCH);
	FAILS(ps(0, 0), EBADF);
	FAILS(waitid(PIDFD, 0, &si, WEXITED), EBADF);
	close(self);

	pid_t c = fork();
	if (!c) for (;;) pause();
	int fd = po(c, 0), nb = po(c, O_NONBLOCK);
	CHECK(fd >= 0 && nb >= 0);
	struct pollfd p = {fd, POLLIN, 0};
	CHECK(poll(&p, 1, 0) == 0);
	CHECK(waitid(PIDFD, fd, &si, WEXITED | WNOHANG) == 0 && si.si_pid == 0);
	FAILS(waitid(PIDFD, nb, &si, WEXITED), EAGAIN);
	// a forked holder sees the exit too, though it is not its child
	pid_t w = fork();
	if (!w) _exit(poll(&p, 1, 10000) == 1 && (p.revents & POLLIN) ? 7 : 8);
	int ep = epoll_create1(0), ws;
	struct epoll_event ev = {.events = EPOLLIN};
	CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) && epoll_wait(ep, &ev, 1, 0) == 0);
	CHECK(ps(fd, SIGTERM) == 0);
	CHECK(epoll_wait(ep, &ev, 1, 10000) == 1 && (ev.events & EPOLLIN));
	CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
	CHECK(waitid(PIDFD, fd, &si, WEXITED | WNOHANG) == 0 && si.si_pid == c && si.si_code == CLD_KILLED && si.si_status == SIGTERM);
	FAILS(waitid(PIDFD, fd, &si, WEXITED), ECHILD);
	FAILS(ps(fd, 0), ESRCH);
	CHECK(waitpid(w, &ws, 0) == w && WIFEXITED(ws) && WEXITSTATUS(ws) == 7);
	close(ep); close(fd); close(nb);

	// a zombie still has a pidfd, readable at once
	if (!(c = fork())) _exit(5);
	CHECK(waitid(P_PID, c, &si, WEXITED | WNOWAIT) == 0);
	p.fd = fd = po(c, 0);
	CHECK(fd >= 0 && poll(&p, 1, 0) == 1);
	CHECK(waitid(PIDFD, fd, &si, WEXITED) == 0 && si.si_status == 5);
	close(fd);
	return 0;
}

static int opens(void) {
	enum { XDEV = 1, NOMAGIC = 2, NOSYM = 4, BENEATH = 8, INROOT = 16 };
	CHECK(!system("rm -rf /tmp/o2 && mkdir -p /tmp/o2/r/d /tmp/o2/r/etc"));
	CHECK(put("/tmp/o2/out", "o") && put("/tmp/o2/r/in", "i") && put("/tmp/o2/r/etc/f", "e"));
	CHECK(!symlink("../in", "/tmp/o2/r/d/rel") && !symlink("../../out", "/tmp/o2/r/d/esc") && !symlink("/etc/f", "/tmp/o2/r/abs"));
	int d = open("/tmp/o2/r", O_RDONLY | O_DIRECTORY);
	CHECK(d >= 0);
	CHECK(holds(o2(d, "in", O_RDONLY, 0, 0), 'i'));
	CHECK(holds(o2(d, "d/rel", O_RDONLY, 0, BENEATH), 'i'));
	CHECK(holds(o2(d, "d/../in", O_RDONLY, 0, BENEATH), 'i'));
	FAILS(o2(d, "../out", O_RDONLY, 0, BENEATH), EXDEV);
	FAILS(o2(d, "d/esc", O_RDONLY, 0, BENEATH), EXDEV);
	FAILS(o2(d, "abs", O_RDONLY, 0, BENEATH), EXDEV);
	FAILS(o2(d, "/tmp/o2/r/in", O_RDONLY, 0, BENEATH), EXDEV);
	CHECK(holds(o2(d, "abs", O_RDONLY, 0, INROOT), 'e'));
	CHECK(holds(o2(d, "/../../in", O_RDONLY, 0, INROOT), 'i'));
	FAILS(o2(d, "d/esc", O_RDONLY, 0, INROOT), ENOENT);
	FAILS(o2(d, "d/rel", O_RDONLY, 0, NOSYM), ELOOP);
	CHECK(holds(o2(d, "etc/f", O_RDONLY, 0, NOSYM), 'e'));
	FAILS(o2(d, "missing/../in", O_RDONLY, 0, BENEATH), ENOENT);
	FAILS(o2(d, "d/esc", O_WRONLY | O_CREAT | O_EXCL, 0600, BENEATH), EEXIST);
	FAILS(o2(-100, "/proc/self/exe", O_RDONLY, 0, NOMAGIC), ELOOP);
	CHECK(holds(o2(d, "in", O_RDONLY, 0, XDEV), 'i'));
	FAILS(o2(d, "/proc/self/status", O_RDONLY, 0, XDEV), EXDEV);
	int n = o2(d, "d/new", O_CREAT | O_RDWR | O_CLOEXEC, 0640, BENEATH);
	struct stat st;
	CHECK(n >= 0 && !fstat(n, &st) && (st.st_mode & 0777) == 0640);
	close(n);
	FAILS(o2(d, "in", O_RDONLY, 0600, 0), EINVAL);
	FAILS(o2(d, "in", O_RDONLY, 0, 1024), EINVAL);
	FAILS(o2(d, "in", O_RDONLY, 0, BENEATH | INROOT), EINVAL);
	uint64_t big[4] = {0, 0, 0, 1};
	FAILS(syscall(437, d, "in", big, 16), EINVAL);
	FAILS(syscall(437, d, "in", big, sizeof big), E2BIG);
	close(d);
	return 0;
}

static int splices(void) {
	static char a[200000], b[200000];
	for (size_t i = 0; i < sizeof a; i++) a[i] = (char)(i * 7 + i / 251);
	int in = open("/tmp/sp.in", O_CREAT | O_TRUNC | O_RDWR, 0600), out = open("/tmp/sp.out", O_CREAT | O_TRUNC | O_RDWR, 0600), p[2];
	CHECK(in >= 0 && out >= 0 && !pipe(p) && write(in, a, sizeof a) == sizeof a);
	FAILS(splice(p[0], NULL, out, NULL, 1, SPLICE_F_NONBLOCK), EAGAIN);
	FAILS(splice(in, NULL, out, NULL, 1, 0), EINVAL);
	loff_t o = 0;
	FAILS(splice(p[0], &o, out, NULL, 1, 0), ESPIPE);
	// one thread fills and drains the pipe: a splice into it must return when it is full, not block
	while (o < (loff_t)sizeof a) {
		ssize_t n = splice(in, &o, p[1], NULL, sizeof a, 0);
		CHECK(n > 0);
		while (n) { ssize_t k = splice(p[0], NULL, out, NULL, (size_t)n, 0); CHECK(k > 0); n -= k; }
	}
	CHECK(splice(in, &o, p[1], NULL, 1, 0) == 0);
	CHECK(pread(out, b, sizeof b, 0) == sizeof b && !memcmp(a, b, sizeof a));
	struct iovec v[2] = {{"hel", 3}, {"lo", 2}}, r = {b, 100};
	CHECK(vmsplice(p[1], v, 2, 0) == 5);
	CHECK(vmsplice(p[0], &r, 1, 0) == 5 && !memcmp(b, "hello", 5));
	FAILS(vmsplice(in, v, 1, 0), EBADF);
	close(p[1]);
	CHECK(splice(p[0], NULL, out, NULL, 1, 0) == 0);
	close(p[0]); close(in); close(out);
	unlink("/tmp/sp.in"); unlink("/tmp/sp.out");
	return 0;
}

// execveat(dfd, path, {"extra2", arg}, flags) in a child: does it print arg?
static int runs(int dfd, const char *path, int flags, const char *arg) {
	int p[2], ws;
	char b[16] = {0}, *av[] = {"extra2", (char *)arg, NULL}, *ev[] = {NULL};
	if (pipe(p)) return 0;
	pid_t c = fork();
	if (!c) { dup2(p[1], 1); syscall(SYS_execveat, dfd, path, av, ev, flags); _exit(1); }
	close(p[1]);
	ssize_t n = read(p[0], b, sizeof b - 1);
	close(p[0]);
	return waitpid(c, &ws, 0) == c && !ws && n > 0 && !strncmp(b, arg, strlen(arg));
}

static int execs(void) {
	char me[512] = {0}, *av[] = {"x", NULL}, *ev[] = {NULL};
	CHECK(readlink("/proc/self/exe", me, sizeof me - 1) > 0);
	int f = open(me, O_RDONLY | O_CLOEXEC);
	char *base = strrchr(me, '/');
	*base++ = 0;
	int d = open(me, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	CHECK(f >= 0 && d >= 0);
	CHECK(runs(d, base, 0, "one") && runs(f, "", AT_EMPTY_PATH, "two"));
	FAILS(syscall(SYS_execveat, d, "", av, ev, 0), ENOENT);
	FAILS(syscall(SYS_execveat, d, "nope", av, ev, 0), ENOENT);
	FAILS(syscall(SYS_execveat, 99, "nope", av, ev, 0), EBADF);
	CHECK(!symlink("/bin/sh", "/tmp/o2/sh"));
	FAILS(syscall(SYS_execveat, d, "/tmp/o2/sh", av, ev, AT_SYMLINK_NOFOLLOW), ELOOP);
	return 0;
}

int main(int argc, char **argv) {
	if (argc > 1) { puts(argv[1]); return 0; }
	if (pidfds() || opens() || splices() || execs()) return 1;
	(void)!system("rm -rf /tmp/o2");
	puts("extra2 ok");
}
