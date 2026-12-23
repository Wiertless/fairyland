// Does a running guest live through iOS suspending the app? Every second it uses one of each thing lxk is built of and
// notes what stopped working, and for how long it was frozen. spikes/app/suspend.sh runs it on the device.
// Usage: suspend SECONDS LOG; without arguments three rounds, then "suspend ok" (the program itself works).
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int st[2], dg[2], pp[2], pt[2], tcp[2], kid[2], ev, tm, tl, ul;
static struct sockaddr_in ta = {.sin_family = AF_INET};
static struct sockaddr_un ua = {.sun_family = AF_UNIX};
static pid_t child;

static int ready(int fd) {
	struct pollfd p = {fd, POLLIN, 0};
	return poll(&p, 1, 1500) == 1 && p.revents & POLLIN;
}
static int pass(int from, int to) {  // a byte gets through
	char b = 0;
	return write(from, "b", 1) == 1 && ready(to) && read(to, &b, 1) == 1 && b == 'b';
}
static int t_stream(void) { return pass(st[0], st[1]) && pass(st[1], st[0]); }
static int t_dgram(void) { return pass(dg[0], dg[1]); }
static int t_pipe(void) { return pass(pp[1], pp[0]); }
static int t_pty(void) { return pass(pt[1], pt[0]); }
static int t_tcp(void) { return pass(tcp[0], tcp[1]) && pass(tcp[1], tcp[0]); }
static int t_event(void) { uint64_t v = 1; return write(ev, &v, 8) == 8 && ready(ev) && read(ev, &v, 8) == 8 && v == 1; }
static int t_timer(void) {
	struct itimerspec i = {.it_value.tv_nsec = 10000000};
	uint64_t v;
	return !timerfd_settime(tm, 0, &i, NULL) && ready(tm) && read(tm, &v, 8) == 8;
}
static int t_accept(int l, const struct sockaddr *a, socklen_t n) {
	int c = socket(a->sa_family, SOCK_STREAM | SOCK_NONBLOCK, 0), r = -1, ok = 0;
	(void)!connect(c, a, n);
	if (ready(l) && (r = accept(l, NULL, NULL)) >= 0) ok = pass(r, c);
	if (r >= 0) close(r);
	close(c);
	return ok;
}
static int t_listen(void) { return t_accept(tl, (struct sockaddr *)&ta, sizeof ta); }
static int t_unix_listen(void) { return t_accept(ul, (struct sockaddr *)&ua, sizeof ua); }
static int t_child(void) { return pass(kid[0], kid[0]); }  // another process answers
static int t_kernel(void) { return !kill(child, 0) && getsid(child) > 0; }
static int t_fork(void) {
	int ws;
	pid_t p = fork();
	if (!p) _exit(5);
	return p > 0 && waitpid(p, &ws, 0) == p && WIFEXITED(ws) && WEXITSTATUS(ws) == 5;
}
static int t_file(void) {
	char n[] = "/tmp/suspend-XXXXXX", b = 0;
	int f = mkstemp(n), ok = f >= 0 && write(f, "f", 1) == 1 && pread(f, &b, 1, 0) == 1 && b == 'f';
	close(f), unlink(n);
	return ok;
}
static const struct { const char *name; int (*f)(void); } T[] = {{"unix stream", t_stream}, {"unix datagram", t_dgram}, {"pipe", t_pipe},
	{"pty", t_pty}, {"tcp connection", t_tcp}, {"eventfd", t_event}, {"timerfd", t_timer}, {"tcp listener", t_listen}, {"unix listener", t_unix_listen},
	{"other process", t_child}, {"kernel server", t_kernel}, {"fork", t_fork}, {"files", t_file}};
#define NT (int)(sizeof T / sizeof *T)

static double clk(clockid_t c) {
	struct timespec t;
	clock_gettime(c, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
#define MUST(c) do { if (!(c)) { perror("suspend: " #c); return 1; } } while (0)

int main(int argc, char **argv) {
	int secs = argc > 2 ? atoi(argv[1]) : 0;
	FILE *out = argc > 2 ? fopen(argv[2], "a") : stdout;
	MUST(out);
	signal(SIGPIPE, SIG_IGN), signal(SIGHUP, SIG_IGN);
	ta.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t l = sizeof ta;
	MUST(!socketpair(AF_UNIX, SOCK_STREAM, 0, st) && !socketpair(AF_UNIX, SOCK_DGRAM, 0, dg) && !socketpair(AF_UNIX, SOCK_STREAM, 0, kid));
	MUST(!pipe(pp) && !openpty(&pt[0], &pt[1], NULL, NULL, NULL) && (ev = eventfd(0, 0)) >= 0 && (tm = timerfd_create(CLOCK_MONOTONIC, 0)) >= 0);
	MUST((tl = socket(AF_INET, SOCK_STREAM, 0)) >= 0 && !bind(tl, (struct sockaddr *)&ta, l) && !listen(tl, 8) && !getsockname(tl, (struct sockaddr *)&ta, &l));
	MUST((tcp[0] = socket(AF_INET, SOCK_STREAM, 0)) >= 0 && !connect(tcp[0], (struct sockaddr *)&ta, l) && (tcp[1] = accept(tl, NULL, NULL)) >= 0);
	snprintf(ua.sun_path, sizeof ua.sun_path, "/tmp/suspend-%d.sock", getpid());
	MUST((ul = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0 && !bind(ul, (struct sockaddr *)&ua, sizeof ua) && !listen(ul, 8));
	child = fork();
	if (!child) {
		char b;
		close(kid[0]);
		while (read(kid[1], &b, 1) == 1) if (write(kid[1], &b, 1) != 1) break;
		_exit(0);
	}
	close(kid[1]);
	double begin = clk(CLOCK_REALTIME), last = begin, mono = clk(CLOCK_MONOTONIC), boot = clk(CLOCK_BOOTTIME);
	unsigned dead = 0, first = 1;
	for (int n = 0; secs ? clk(CLOCK_REALTIME) - begin < secs : n < 3; n++) {
		double now = clk(CLOCK_REALTIME), m = clk(CLOCK_MONOTONIC), b = clk(CLOCK_BOOTTIME);
		time_t s = (time_t)now;
		char hm[16];
		strftime(hm, sizeof hm, "%H:%M:%S", localtime(&s));
		if (now - last > 5) fprintf(out, "%s frozen for %.0f s (monotonic clock %.0f s, boottime %.0f s)\n", hm, now - last, m - mono, b - boot);
		last = now, mono = m, boot = b;
		for (int i = 0; i < NT; i++) {
			int ok = T[i].f();
			if (ok != !(dead >> i & 1)) fprintf(out, "%s %s: %s\n", hm, T[i].name, ok ? "works again" : "DEAD");
			dead = (dead & ~(1u << i)) | (unsigned)!ok << i;
		}
		if (first && secs) fprintf(out, "%s started, pid %d, %d kinds watched\n", hm, getpid(), NT);
		first = 0;
		fflush(out);
		if (secs) fsync(fileno(out)), sleep(1);
	}
	unlink(ua.sun_path);
	kill(child, SIGKILL);
	fprintf(out, dead ? "suspend: something is dead\n" : "suspend ok\n");
	return dead != 0;
}
