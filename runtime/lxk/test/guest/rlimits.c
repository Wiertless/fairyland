// lxk guest test: resource limits: soft/hard rules, inheritance over fork, vfork and exec, other processes and
// /proc/PID/limits, RLIMIT_NOFILE (EMFILE, EBADF, EINVAL; open fds stay usable at 0) and RLIMIT_FSIZE (SIGXFSZ, EFBIG).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)
static void reap(int pid) { int st; CHECK(waitpid(pid, &st, 0) == pid && st == 0); }
static volatile int xfsz;
static void on_xfsz(int s) { (void)s; xfsz++; }

static struct rlimit get(int res) {
	struct rlimit l;
	CHECK(getrlimit(res, &l) == 0);
	return l;
}
static int set(int res, rlim_t cur, rlim_t max) {
	struct rlimit l = {cur, max};
	return setrlimit(res, &l);
}
static void proc_line(int pid, const char *name, char *out) {
	char path[64], line[256];
	snprintf(path, sizeof path, "/proc/%d/limits", pid);
	FILE *f = fopen(path, "r");
	CHECK(f);
	out[0] = 0;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, name, strlen(name))) strcpy(out, line);
	fclose(f);
}

static void nofile(void) {
	struct rlimit l = get(RLIMIT_NOFILE);
	CHECK(l.rlim_cur >= 64 && l.rlim_max >= l.rlim_cur);
	int sv[2], p[2];
	CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
	CHECK(set(RLIMIT_NOFILE, 16, l.rlim_max) == 0 && get(RLIMIT_NOFILE).rlim_cur == 16);
	int last = -1, n;
	while ((n = open("/dev/null", O_RDONLY)) >= 0) last = n;
	CHECK(errno == EMFILE && last == 15);
	CHECK(dup(0) == -1 && errno == EMFILE);
	CHECK(pipe(p) == -1 && errno == EMFILE);
	CHECK(socket(AF_UNIX, SOCK_STREAM, 0) == -1 && errno == EMFILE);
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, p) == -1 && errno == EMFILE);
	CHECK(open("/tmp/rl-new", O_CREAT | O_WRONLY, 0600) == -1 && errno == EMFILE && access("/tmp/rl-new", F_OK) == -1);
	CHECK(fcntl(0, F_DUPFD, 16) == -1 && errno == EINVAL);
	CHECK(fcntl(0, F_DUPFD, 3) == -1 && errno == EMFILE);
	CHECK(dup2(0, 16) == -1 && errno == EBADF);
	CHECK(dup2(0, 15) == 15);  // below the limit, replacing
	// one free: a pipe needs two
	close(15);
	CHECK(pipe(p) == -1 && errno == EMFILE);
	CHECK(dup(0) == 15);
	// a passed fd that does not fit is dropped
	char c[CMSG_SPACE(sizeof(int))] = {0}, b = 0;
	struct iovec iov = {&b, 1};
	struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = c, .msg_controllen = sizeof c};
	struct cmsghdr *h = CMSG_FIRSTHDR(&m);
	h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(h), &(int){0}, sizeof(int));
	CHECK(sendmsg(sv[0], &m, 0) == 1);
	CHECK(recvmsg(sv[1], &m, 0) == 1 && (m.msg_flags & MSG_CTRUNC));
	// sandboxes set 0 or 1 with fds open: those keep working, only new ones fail
	CHECK(set(RLIMIT_NOFILE, 0, l.rlim_max) == 0);
	CHECK(write(sv[0], "z", 1) == 1 && read(sv[1], &b, 1) == 1 && b == 'z');
	CHECK(dup(sv[0]) == -1 && errno == EMFILE);
	struct pollfd pf[2] = {{sv[0], POLLOUT, 0}, {sv[1], POLLOUT, 0}};
	CHECK(poll(pf, 1, 0) == -1 && errno == EINVAL);
	CHECK(poll(NULL, 0, 0) == 0);
	CHECK(set(RLIMIT_NOFILE, 1, l.rlim_max) == 0);
	CHECK(poll(pf, 1, 0) == 1 && poll(pf, 2, 0) == -1 && errno == EINVAL);
	CHECK(set(RLIMIT_NOFILE, l.rlim_cur, l.rlim_max) == 0);
	for (int i = 3; i < 16; i++) close(i);
}

static void fsize(void) {
	signal(SIGXFSZ, on_xfsz);
	char b[64] = {0};
	unlink("/tmp/rl-fs");
	int fd = open("/tmp/rl-fs", O_CREAT | O_RDWR, 0600);
	CHECK(fd >= 0);
	CHECK(set(RLIMIT_FSIZE, 100, RLIM_INFINITY) == 0);
	CHECK(write(fd, b, 64) == 64);
	CHECK(write(fd, b, 64) == 36 && xfsz == 0);  // cut at the limit
	CHECK(write(fd, b, 1) == -1 && errno == EFBIG && xfsz == 1);
	CHECK(write(fd, b, 0) == 0);
	CHECK(pwrite(fd, b, 10, 95) == 5);
	CHECK(pwrite(fd, b, 1, 100) == -1 && errno == EFBIG && xfsz == 2);
	struct iovec iv[2] = {{b, 8}, {b, 8}};
	CHECK(lseek(fd, 90, SEEK_SET) == 90);
	CHECK(writev(fd, iv, 2) == 10);
	CHECK(pwritev(fd, iv, 2, 96) == 4);
	CHECK(ftruncate(fd, 101) == -1 && errno == EFBIG && xfsz == 3);
	CHECK(ftruncate(fd, 100) == 0);
	CHECK(truncate("/tmp/rl-fs", 200) == -1 && errno == EFBIG && xfsz == 4);
	CHECK(syscall(SYS_fallocate, fd, 0, 0, 101) == -1 && errno == EFBIG && xfsz == 5);
	CHECK(write(1, "", 0) == 0);
	int p[2];
	CHECK(pipe(p) == 0 && write(p[1], b, 64) == 64 && write(p[1], b, 64) == 64);  // not a file: no limit
	int pid = fork();
	if (!pid) { signal(SIGXFSZ, SIG_DFL); pwrite(fd, b, 1, 200); _exit(0); }
	int st;
	CHECK(waitpid(pid, &st, 0) == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGXFSZ);
	CHECK(set(RLIMIT_FSIZE, RLIM_INFINITY, RLIM_INFINITY) == 0);
	CHECK(pwrite(fd, b, 1, 200) == 1);
	close(fd); close(p[0]); close(p[1]);
	unlink("/tmp/rl-fs");
}

int main(int argc, char **argv) {
	alarm(30);
	if (argc > 1) {  // exec image: the limits came along
		CHECK(get(RLIMIT_CORE).rlim_cur == 12345);
		CHECK(get(RLIMIT_NOFILE).rlim_cur == 64);
		return 0;
	}
	struct rlimit l = get(RLIMIT_STACK);
	CHECK(l.rlim_cur == 8 << 20 && l.rlim_max >= l.rlim_cur);
	CHECK(getrlimit(16, &l) == -1 && errno == EINVAL);
	CHECK(set(RLIMIT_CORE, 2, 1) == -1 && errno == EINVAL);
	CHECK(set(16, 1, 1) == -1 && errno == EINVAL);
	l = get(RLIMIT_NOFILE);
	CHECK(set(RLIMIT_NOFILE, l.rlim_cur, 1u << 30) == -1 && errno == EPERM);  // above fs.nr_open, even for root
	nofile();
	fsize();
	// prlimit returns the old value and sets the new one
	struct rlimit old, nw = {7, 20000000};
	CHECK(set(RLIMIT_CORE, 5, RLIM_INFINITY) == 0);
	nw.rlim_max = RLIM_INFINITY;
	CHECK(prlimit(0, RLIMIT_CORE, &nw, &old) == 0 && old.rlim_cur == 5);
	CHECK(prlimit(getpid(), RLIMIT_CORE, NULL, &old) == 0 && old.rlim_cur == 7);
	CHECK(prlimit(999999, RLIMIT_CORE, NULL, &old) == -1 && errno == ESRCH);
	// inherited by fork; the child's changes stay its own
	CHECK(set(RLIMIT_CORE, 12345, RLIM_INFINITY) == 0);
	int go[2], back[2];
	CHECK(pipe(go) == 0 && pipe(back) == 0);
	char c;
	int pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		close(go[1]); close(back[0]);
		CHECK(get(RLIMIT_CORE).rlim_cur == 12345);
		CHECK(set(RLIMIT_CORE, 111, RLIM_INFINITY) == 0);
		CHECK(write(back[1], "a", 1) == 1);
		CHECK(read(go[0], &c, 1) == 1);
		CHECK(get(RLIMIT_CORE).rlim_cur == 222);  // set from outside
		_exit(0);
	}
	close(go[0]); close(back[1]);
	CHECK(read(back[0], &c, 1) == 1);
	CHECK(get(RLIMIT_CORE).rlim_cur == 12345);
	CHECK(prlimit(pid, RLIMIT_CORE, NULL, &old) == 0 && old.rlim_cur == 111);
	char line[256];
	proc_line(pid, "Max core file size", line);
	CHECK(strstr(line, "111") && strstr(line, "unlimited") && strstr(line, "bytes"));
	nw = (struct rlimit){222, RLIM_INFINITY};
	CHECK(prlimit(pid, RLIMIT_CORE, &nw, &old) == 0 && old.rlim_cur == 111);
	proc_line(pid, "Max core file size", line);
	CHECK(strstr(line, "222"));
	CHECK(write(go[1], "a", 1) == 1);
	reap(pid);
	proc_line(getpid(), "Max stack size", line);
	CHECK(strstr(line, "8388608"));
	// vfork and exec (posix_spawn), fork and exec
	struct rlimit nf = get(RLIMIT_NOFILE);
	CHECK(set(RLIMIT_NOFILE, 64, nf.rlim_max) == 0);
	char *av[] = {argv[0], "exec", NULL};
	extern char **environ;
	CHECK(posix_spawn(&pid, argv[0], NULL, NULL, av, environ) == 0);
	reap(pid);
	pid = fork();
	if (!pid) { execv(argv[0], av); _exit(1); }
	reap(pid);
	pid = vfork();
	if (!pid) {
		struct rlimit v = {4321, RLIM_INFINITY};
		setrlimit(RLIMIT_CORE, &v);
		_exit(0);
	}
	reap(pid);
	CHECK(get(RLIMIT_CORE).rlim_cur == 12345);  // a vfork child's limits are its own
	// only root raises a hard limit
	pid = fork();
	if (!pid) {
		int root = getuid() == 0;
		if (root) CHECK(set(RLIMIT_CORE, 1, 100) == 0);
		if (root && set(RLIMIT_CORE, 1, 200) == 0) {  // not in a container without CAP_SYS_RESOURCE
			CHECK(set(RLIMIT_CORE, 1, 100) == 0);
			CHECK(setgid(1000) == 0 && setuid(1000) == 0);
		} else {
			root = 0;
			CHECK(set(RLIMIT_CORE, 1, 100) == 0);
		}
		CHECK(set(RLIMIT_CORE, 1, 200) == -1 && errno == EPERM);
		CHECK(set(RLIMIT_CORE, 100, 100) == 0);
		CHECK(set(RLIMIT_CORE, 0, 50) == 0);
		if (root) CHECK(prlimit(getppid(), RLIMIT_CORE, NULL, &old) == -1 && errno == EPERM);
		_exit(0);
	}
	reap(pid);
	puts("rlimits ok");
	return 0;
}
