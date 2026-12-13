// ptys: openpty names a /dev/pts node that stats as a char device; a session child on the slave reads a line
// (echo + ONLCR seen on the master), ^C kills its foreground group with SIGINT, ^D ends a read with 0.
#include <errno.h>
#include <pty.h>
#include <signal.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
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

int main(void) {
	alarm(30);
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
	{  // session leader exit hangs up its controlling pty: the master reads the output, then EOF/EIO (busybox script)
		int hm, hs;
		if (openpty(&hm, &hs, NULL, NULL, NULL)) FAIL("openpty 2");
		pid_t h = fork();
		if (h == 0) {
			setsid();
			ioctl(hs, TIOCSCTTY, 0);
			write(hs, "bye", 3);
			_exit(0);
		}
		close(hs);  // the parent keeps no slave fd (Linux would also hang up while one is open)
		char hb[64];
		size_t hn = 0;
		for (;;) {
			ssize_t k = read(hm, hb + hn, sizeof hb - 1 - hn);
			if (k <= 0) break;
			hn += (size_t)k;
		}
		hb[hn] = 0;
		if (!strstr(hb, "bye")) FAIL("hangup: output lost [%s]", hb);
		waitpid(h, NULL, 0);
		close(hm);
	}
	printf("pty ok\n");
	return 0;
}
