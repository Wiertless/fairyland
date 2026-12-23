// What a terminal's reader gets in each mode: one line a read (what was typed ahead stays for the next program), VMIN and
// VTIME, ^S ^Q ^V ^R, flushing; and the ioctls newer programs use. Prints "ttymodes ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static volatile int at;
#define CHECK(c) do { at = __LINE__; if (!(c)) { printf("ttymodes FAIL line %d: %s (errno %d) [%s]\n", __LINE__, #c, errno, buf); fflush(stdout); _exit(1); } } while (0)

static char buf[512];
static int m, s;

static void late(int sig) {
	(void)sig;
	char b[80];
	int n = snprintf(b, sizeof b, "ttymodes FAIL: hangs at line %d\n", at);
	(void)!write(1, b, (size_t)n);
	_exit(1);
}
static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void type(const char *t) { CHECK(write(m, t, strlen(t)) == (ssize_t)strlen(t)); usleep(30000); }
static ssize_t get(size_t n) {
	memset(buf, 0, sizeof buf);
	return read(s, buf, n);
}
static int is(const char *want) {  // the next read of the slave
	ssize_t k = get(sizeof buf - 1);
	return k == (ssize_t)strlen(want) && !memcmp(buf, want, (size_t)k);
}
static const char *shown(void) {  // what the master has to show, up to now
	static char b[2048];
	size_t n = 0;
	struct pollfd p = {m, POLLIN, 0};
	while (n < sizeof b - 1 && poll(&p, 1, 60) == 1 && p.revents & POLLIN) {
		ssize_t k = read(m, b + n, sizeof b - 1 - n);
		if (k <= 0) break;
		n += (size_t)k;
	}
	b[n] = 0;
	snprintf(buf, sizeof buf, "%s", b);
	return b;
}
static void mode(int raw, int vmin, int vtime) {
	struct termios t;
	CHECK(!tcgetattr(s, &t));
	if (raw) t.c_lflag &= ~(tcflag_t)(ICANON | ECHO); else t.c_lflag |= ICANON | ECHO;
	if (raw) t.c_cc[VMIN] = (cc_t)vmin, t.c_cc[VTIME] = (cc_t)vtime; else t.c_cc[VEOF] = 4, t.c_cc[VEOL] = 0;
	CHECK(!tcsetattr(s, TCSANOW, &t));
}
static pid_t later(int ms, const char *t) {
	pid_t p = fork();
	if (!p) { usleep((useconds_t)ms * 1000); (void)!write(m, t, strlen(t)); _exit(0); }
	return p;
}
static pid_t puts_(int fd, const char *t) {
	pid_t p = fork();
	if (!p) _exit(write(fd, t, strlen(t)) < 0);
	usleep(50000);
	return p;
}
static void done(pid_t p) { CHECK(waitpid(p, NULL, 0) == p); }

int main(void) {
	signal(SIGALRM, late);
	alarm(20);
	CHECK(!openpty(&m, &s, NULL, NULL, NULL));

	// canonical: a line at a time, whatever the buffer; a long line in pieces
	type("one\ntwo words\n\nfour\n");
	CHECK(is("one\n") && is("two words\n") && is("\n"));
	CHECK(get(2) == 2 && !memcmp(buf, "fo", 2) && is("ur\n"));
	type("ab\x04");  // ^D: what there is, without a newline
	CHECK(is("ab"));
	type("next\n");
	CHECK(is("next\n"));
	type("\x04");  // on an empty line: the end, for one read, and poll hears of it
	struct pollfd pf = {s, POLLIN, 0};
	CHECK(poll(&pf, 1, 1000) == 1 && get(10) == 0 && poll(&pf, 1, 100) == 0);
	type("line\n\x04" "cd\x04\x04" "after\n");  // in its place among what is typed ahead
	CHECK(is("line\n") && get(10) == 0 && is("cd") && get(10) == 0 && is("after\n"));
	type("ls");  // a line begun before the terminal goes raw is input then, and no part of a later one
	mode(1, 1, 0);
	CHECK(is("ls"));
	mode(0, 0, 0);
	type("later\n");
	CHECK(is("later\n"));
	type("x\ny\n");  // typed ahead: the next program gets its line
	CHECK(is("x\n"));
	pid_t p = fork();
	if (!p) { dup2(s, 0); execl("/bin/sh", "sh", "-c", "read l; [ \"$l\" = y ]", (char *)0); _exit(9); }
	int ws;
	CHECK(waitpid(p, &ws, 0) == p && ws == 0);
	CHECK(!fcntl(s, F_SETFL, O_NONBLOCK) && get(10) == -1 && errno == EAGAIN);
	type("part");
	CHECK(get(10) == -1 && errno == EAGAIN);  // no line yet
	type("ial\n");
	CHECK(is("partial\n") && !fcntl(s, F_SETFL, 0));

	// editing: ^V takes the next one as it is, ^R shows the line again, ^W a word, ^U all
	shown();
	type("a\x16\x03" "b\n");
	CHECK(is("a\x03" "b\n"));
	CHECK(!strcmp(shown(), "a^\b^Cb\r\n"));
	type("re do\x12");
	CHECK(!strcmp(shown(), "re do^R\r\nre do"));
	type("\x17" "x\x15" "new\n");
	CHECK(is("new\n"));
	shown();
	type("q\x16\x01\x7f" "z\n");  // erasing a control character takes both columns
	CHECK(is("qz\n") && !strcmp(shown(), "q^\b^A\b \b\b \bz\r\n"));

	// ^S holds the output, ^Q lets it go; neither is input
	type("\x13");
	p = puts_(s, "held");  // (the writer may have to wait)
	CHECK(!*shown());
	type("\x11");
	CHECK(!strcmp(shown(), "held"));
	done(p);
	CHECK(!tcflow(s, TCOOFF));  // a stop of its own, which ^Q does not end
	p = puts_(s, "again");
	type("\x11");
	CHECK(!*shown());
	CHECK(!tcflow(s, TCOON) && !strcmp(shown(), "again"));
	done(p);
	type("\x13");
	p = puts_(s, "more");
	CHECK(!*shown());
	struct termios ix, was;
	CHECK(!tcgetattr(s, &was));
	ix = was, ix.c_iflag &= ~(tcflag_t)IXON;  // without flow control nothing stays stopped
	CHECK(!tcsetattr(s, TCSANOW, &ix) && !strcmp(shown(), "more") && !tcsetattr(s, TCSANOW, &was));
	done(p);
	type("ok\n");
	CHECK(is("ok\n"));
	shown();

	// flushing drops what nobody read
	type("gone\nand this");
	CHECK(!tcflush(s, TCIFLUSH));
	type("kept\n");
	CHECK(is("kept\n"));
	type("gone too\n");
	struct termios t;
	CHECK(!tcgetattr(s, &t) && !tcsetattr(s, TCSAFLUSH, &t));
	type("kept 2\n");
	CHECK(is("kept 2\n"));

	// raw: VMIN and VTIME
	double t0;
	mode(1, 0, 0);
	t0 = now();
	CHECK(get(10) == 0 && now() - t0 < 0.1);  // looks and goes on
	type("k");
	CHECK(is("k"));
	mode(1, 0, 3);
	t0 = now();
	CHECK(get(10) == 0 && now() - t0 > 0.25 && now() - t0 < 1);
	p = later(100, "l");
	t0 = now();
	CHECK(is("l") && now() - t0 < 0.29);
	done(p);
	mode(1, 3, 0);
	type("12");
	p = later(150, "345");
	t0 = now();
	ssize_t k = get(10);
	CHECK((k == 3 || k == 5) && !memcmp(buf, "12345", (size_t)k) && now() - t0 > 0.1);
	done(p);
	if (k == 3) CHECK(tcflush(s, TCIFLUSH) == 0);
	mode(1, 5, 2);  // a pause between two bytes ends it
	type("ab");
	t0 = now();
	CHECK(is("ab") && now() - t0 > 0.1 && now() - t0 < 1);
	mode(1, 1, 0);
	type("a\nb\n\x04");  // no lines, no ^D
	CHECK(is("a\nb\n\x04"));
	mode(0, 0, 0);

	// struct termios2, the peer without its name, a signal from the master
	struct { uint32_t c[4]; uint8_t line, cc[19]; uint32_t in, out; } t2;
	memset(&t2, 0, sizeof t2);
	CHECK(!ioctl(s, 0x802c542a, &t2) && t2.c[3] & ICANON && t2.cc[VINTR] == 3 && t2.out == 38400);
	t2.c[3] &= ~(uint32_t)ECHO;
	CHECK(!ioctl(s, 0x402c542b, &t2) && !tcgetattr(s, &t) && !(t.c_lflag & ECHO));
	int peer = ioctl(m, 0x5441, O_RDWR | O_NOCTTY | O_CLOEXEC);
	CHECK(peer >= 0 && isatty(peer) && fcntl(peer, F_GETFD) == FD_CLOEXEC);
	shown();
	CHECK(write(peer, "peer", 4) == 4 && !strcmp(shown(), "peer"));
	close(peer);
	int v = -1;
	CHECK(!ioctl(s, TIOCOUTQ, &v) && v >= 0);
	p = fork();
	if (!p) { close(m); setsid(); ioctl(s, TIOCSCTTY, 0); (void)!write(s, "!", 1); for (;;) pause(); }
	CHECK(!strcmp(shown(), "!") || !strcmp(shown(), "!"));
	CHECK(ioctl(m, 0x40045436, SIGTERM) == -1 && errno == EINVAL && !ioctl(m, 0x40045436, SIGINT));  // TIOCSIG
	CHECK(waitpid(p, &ws, 0) == p && WIFSIGNALED(ws) && WTERMSIG(ws) == SIGINT);
	puts("ttymodes ok");
	return 0;
}
