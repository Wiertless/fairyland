#define _GNU_SOURCE
// ptys: openpty names a /dev/pts node that stats as a char device; a session child on the slave reads a line
// (echo + ONLCR seen on the master), ^C kills its foreground group with SIGINT, ^D ends a read with 0.
#include <errno.h>
#include <pty.h>
#include <signal.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define FAIL(...) do { printf("pty FAIL: " __VA_ARGS__); printf("\n"); return 1; } while (0)

static char got[4096];
static size_t ngot;

// Reads the master until `want` shows up (or 5 s pass).
static int expect(int m, const char *want) {
	for (int tries = 0; tries < 500; tries++) {
		if (strstr(got, want)) return 0;
		fd_set r;
		FD_ZERO(&r);
		FD_SET(m, &r);
		struct timeval tv = {0, 10000};
		if (select(m + 1, &r, 0, 0, &tv) > 0) {
			ssize_t k = read(m, got + ngot, sizeof got - 1 - ngot);
			if (k > 0) { ngot += (size_t)k; got[ngot] = 0; }
		}
	}
	return -1;
}

static pid_t child_on(int s, int m, int mode) {
	pid_t p = fork();
	if (p) return p;
	close(m);
	setsid();
	if (ioctl(s, TIOCSCTTY, 0)) _exit(10);
	int ct = open("/dev/tty", O_RDWR);  // the new controlling tty, before it is on fds 0-2 (as dropbear)
	if (ct < 0 || !isatty(ct)) _exit(12);
	close(ct);
	dup2(s, 0); dup2(s, 1); dup2(s, 2);
	if (s > 2) close(s);
	char line[256];
	if (mode == 0) {  // a line, then wait for ^C
		if (!fgets(line, sizeof line, stdin)) _exit(11);
		printf("got:%s", line);
		fflush(stdout);
		for (;;) pause();
	}
	ssize_t n = read(0, line, sizeof line);  // mode 1: ^D on an empty line
	printf("eof:%d\n", (int)n);
	fflush(stdout);
	_exit(0);
}

// both ends made by another process and sent over a socket (sshd's privileged part, tmux's client) are a terminal still
static int passed(void) {
	int sv[2], st = 0, m, s;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) FAIL("socketpair");
	union { struct cmsghdr h; char b[CMSG_SPACE(2 * sizeof(int))]; } u = {0};
	char c = 'x', name[64], *n;
	struct iovec v = {&c, 1};
	struct msghdr h = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b};
	pid_t p = fork();
	if (!p) {
		int fds[2];
		if (openpty(&fds[0], &fds[1], NULL, NULL, NULL)) _exit(1);
		u.h.cmsg_level = SOL_SOCKET, u.h.cmsg_type = SCM_RIGHTS, u.h.cmsg_len = CMSG_LEN(sizeof fds);
		memcpy(CMSG_DATA(&u.h), fds, sizeof fds);
		_exit(sendmsg(sv[1], &h, 0) != 1 || read(sv[1], &c, 1) != 1);
	}
	if (recvmsg(sv[0], &h, 0) != 1 || u.h.cmsg_len != CMSG_LEN(2 * sizeof(int))) FAIL("recvmsg");
	memcpy(&m, CMSG_DATA(&u.h), sizeof m), memcpy(&s, CMSG_DATA(&u.h) + sizeof m, sizeof s);
	struct winsize w = {.ws_row = 33, .ws_col = 77}, r = {0};
	if (!isatty(m) || !isatty(s) || ptsname_r(m, name, sizeof name) || !(n = ttyname(s)) || strcmp(n, name)) FAIL("passed: no terminal");
	if (ioctl(m, TIOCSWINSZ, &w) || ioctl(s, TIOCGWINSZ, &r) || r.ws_col != 77) FAIL("passed: size");
	if (write(sv[0], "x", 1) != 1 || waitpid(p, &st, 0) != p || st) FAIL("passed: status %#x", st);
	ngot = 0, memset(got, 0, sizeof got);
	pid_t k = child_on(s, m, 0);
	close(s);
	if (write(m, "hey\n", 4) != 4 || expect(m, "got:hey")) FAIL("passed: no line [%s]", got);
	if (write(m, "\x03", 1) != 1 || waitpid(k, &st, 0) != k || !WIFSIGNALED(st) || WTERMSIG(st) != SIGINT) FAIL("passed: ^C %#x", st);
	close(m), close(sv[0]), close(sv[1]);
	ngot = 0, memset(got, 0, sizeof got);
	return 0;
}

int main(void) {
	alarm(30);
	if (passed()) return 1;
	if (epoll_create1(EPOLL_CLOEXEC) < 0) FAIL("epoll");  // open while forking (labwc): a kqueue on Darwin
	pid_t me = getpid(), vc = vfork();  // busybox timeout: the vfork child's getppid() is the pid it later kills
	if (vc == 0) _exit(getppid() == me ? 0 : 1);
	int vs;
	if (vc < 0 || waitpid(vc, &vs, 0) != vc || !WIFEXITED(vs) || WEXITSTATUS(vs)) FAIL("vfork child getppid");
	int m, s;
	char name[64];
	if (openpty(&m, &s, name, NULL, NULL)) FAIL("openpty: %s", strerror(errno));
	if (strncmp(name, "/dev/pts/", 9)) FAIL("name %s", name);
	struct stat st;
	if (stat(name, &st) || !S_ISCHR(st.st_mode)) FAIL("stat %s", name);
	if (!isatty(s) || !isatty(m)) FAIL("isatty");
	const char *tn = ttyname(s);  // dropbear: /proc/self/fd/N link + stat must match the fd
	if (!tn || strcmp(tn, name)) FAIL("ttyname %s vs %s", tn ? tn : strerror(errno), name);
	struct winsize ws = {.ws_row = 40, .ws_col = 100};
	if (ioctl(m, TIOCSWINSZ, &ws)) FAIL("TIOCSWINSZ");
	struct winsize w2 = {0};
	if (ioctl(s, TIOCGWINSZ, &w2) || w2.ws_col != 100) FAIL("TIOCGWINSZ %d", w2.ws_col);

	pid_t c = child_on(s, m, 0);
	if (write(m, "hello\r", 6) != 6) FAIL("write");
	if (expect(m, "got:hello\r\n")) FAIL("no line back: [%s]", got);
	if (!strstr(got, "hello\r\n")) FAIL("no echo: [%s]", got);
	if (write(m, "\x03", 1) != 1) FAIL("write ^C");
	int ws_;
	if (waitpid(c, &ws_, 0) != c || !WIFSIGNALED(ws_) || WTERMSIG(ws_) != SIGINT) FAIL("^C: status %#x", ws_);

	ngot = 0; got[0] = 0;
	c = child_on(s, m, 1);
	usleep(200000);  // the child is reading
	if (write(m, "\x04", 1) != 1) FAIL("write ^D");
	if (expect(m, "eof:0")) FAIL("^D: [%s]", got);
	// waitid (labwc's spawn): WNOWAIT leaves the child waitable for the waitpid after it
	siginfo_t si = {0};
	if (waitid(P_PID, c, &si, WEXITED | WNOWAIT) || si.si_pid != c || si.si_signo != SIGCHLD || si.si_code != CLD_EXITED)
		FAIL("waitid: pid %d signo %d code %d", si.si_pid, si.si_signo, si.si_code);
	if (waitpid(c, &ws_, 0) != c) FAIL("waitpid after WNOWAIT");
	if (waitid(P_ALL, 0, &si, WEXITED | WNOHANG) != -1 || errno != ECHILD) FAIL("waitid ECHILD");
	// packet mode (VTE turns it on): data read from the master leads with TIOCPKT_DATA (0)
	int m3, s3, on = 1;
	if (openpty(&m3, &s3, NULL, NULL, NULL)) FAIL("openpty 2");
	if (ioctl(m3, TIOCPKT, &on)) FAIL("TIOCPKT: %s", strerror(errno));
	if (write(s3, "pk", 2) != 2) FAIL("write slave");
	char pk[8] = {9, 9, 9};
	ssize_t pn = read(m3, pk, sizeof pk);
	if (pn < 2 || pk[0] != 0 || pk[1] != 'p') FAIL("packet read %zd %d %d", pn, pk[0], pk[1]);
	on = 0;
	if (ioctl(m3, TIOCPKT, &on) || write(s3, "q", 1) != 1) FAIL("packet off");
	if (pn == 2 && (read(m3, pk, sizeof pk) != 1 || pk[0] != 'k')) FAIL("rest of the data %d", pk[0]);
	close(m3), close(s3);
	printf("pty ok\n");
	return 0;
}
