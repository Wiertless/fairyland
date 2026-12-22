// A unix server whose connection queue is full: connect waits for it (or says EAGAIN), it is not refused. Many clients
// starting at once meet that. Prints "backlog ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *what = "";
#define CHECK(c) do { if (!(c)) { printf("backlog FAIL (%s) line %d: %s (errno %d)\n", what, __LINE__, #c, errno); fflush(stdout); _exit(1); } } while (0)

static struct sockaddr_un addr;
static socklen_t alen;
static int type;

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void name(int abstract) {
	memset(&addr, 0, sizeof addr);
	addr.sun_family = AF_UNIX;
	int n = snprintf(addr.sun_path + abstract, sizeof addr.sun_path - 1, "/tmp/backlog-%d", getpid());
	alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)abstract + (size_t)n);
	if (!abstract) unlink(addr.sun_path);
}
static int server(int backlog) {
	int s = socket(AF_UNIX, type, 0);
	CHECK(s >= 0 && !bind(s, (struct sockaddr *)&addr, alen));
	if (backlog >= 0) CHECK(!listen(s, backlog));
	return s;
}
static int client(int flags) {
	int c = socket(AF_UNIX, type | flags, 0);
	CHECK(c >= 0);
	return c;
}
static int conn(int c) { return connect(c, (struct sockaddr *)&addr, alen); }

struct job { int c, r, e; double took; pthread_t t; volatile int in; };
static void *waits(void *a) {
	struct job *j = a;
	double t = now();
	j->in = 1;
	j->r = conn(j->c);
	j->e = errno;
	j->took = now() - t;
	return NULL;
}
static void begin(struct job *j) {
	*j = (struct job){.c = client(0)};
	CHECK(!pthread_create(&j->t, NULL, waits, j));
	while (!j->in) usleep(1000);
	usleep(100000);
}
static void end(struct job *j) { CHECK(!pthread_join(j->t, NULL)); }

static volatile sig_atomic_t hits;
static void on_sig(int s) { (void)s; hits++; }

static void one(void) {
	int s = server(1), c[2], a;
	for (int i = 0; i < 2; i++) CHECK((c[i] = client(0)) >= 0 && !conn(c[i]));  // one more than asked for
	int n = client(SOCK_NONBLOCK);
	CHECK(conn(n) == -1 && errno == EAGAIN);
	int t = client(0);
	struct timeval tv = {0, 150000};
	double t0 = now();
	CHECK(!setsockopt(t, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) && conn(t) == -1 && errno == EAGAIN && now() - t0 > 0.14 && now() - t0 < 2);

	struct job j;
	begin(&j);  // waits until one is accepted
	CHECK((a = accept(s, NULL, NULL)) >= 0);
	end(&j);
	CHECK(j.r == 0 && j.took > 0.09);
	char b = 0;
	CHECK(write(j.c, "h", 1) == 1);
	close(a);
	CHECK(conn(n) == -1 && errno == EAGAIN);  // full again
	for (int i = 0; i < 2; i++) CHECK((a = accept(s, NULL, NULL)) >= 0 && (i == 0 || (read(a, &b, 1) == 1 && b == 'h')) && !close(a));
	CHECK(!conn(n));  // the same socket, now there is room
	close(j.c), close(t), close(c[0]), close(c[1]);

	// signals
	int f = client(0);
	CHECK(!conn(f));
	for (int restart = 0; restart < 2; restart++) {
		struct sigaction sa = {.sa_handler = on_sig, .sa_flags = restart ? SA_RESTART : 0};
		sigaction(SIGUSR1, &sa, NULL);
		hits = 0;
		begin(&j);
		CHECK(!pthread_kill(j.t, SIGUSR1));
		if (restart) {
			usleep(100000);
			CHECK((a = accept(s, NULL, NULL)) >= 0);
			close(a);
		}
		end(&j);
		CHECK(hits == 1 && (restart ? j.r == 0 : j.r == -1 && j.e == EINTR));
		close(j.c);
	}
	// the server goes while somebody waits
	begin(&j);
	close(s);
	end(&j);
	CHECK(j.r == -1 && j.e == ECONNREFUSED);
	close(j.c), close(n), close(f);
	n = client(0);
	CHECK(conn(n) == -1 && errno == ECONNREFUSED);  // nobody there: at once
	if (addr.sun_path[0]) unlink(addr.sun_path);
	s = server(-1);
	CHECK(conn(n) == -1 && errno == ECONNREFUSED);  // bound, not listening
	close(n), close(s);
	if (addr.sun_path[0]) unlink(addr.sun_path);
}

static void storm(void) {  // 30 processes at once, a server that takes its time
	int s = server(3);
	for (int i = 0; i < 30; i++) {
		pid_t p = fork();
		CHECK(p >= 0);
		if (p) continue;
		char b = 0;
		int c = client(0);
		if (conn(c)) { printf("backlog FAIL: client %d: errno %d\n", i, errno); fflush(stdout); _exit(1); }
		_exit(read(c, &b, 1) == 1 && b == 'k' ? 0 : 2);
	}
	usleep(500000);
	for (int i = 0; i < 30; i++) {
		int a = accept(s, NULL, NULL);
		CHECK(a >= 0 && write(a, "k", 1) == 1);
		close(a);
		usleep(5000);
	}
	int ws;
	for (int i = 0; i < 30; i++) CHECK(wait(&ws) > 0 && ws == 0);
	close(s);
	if (addr.sun_path[0]) unlink(addr.sun_path);
}

int main(void) {
	alarm(60);
	for (int i = 0; i < 4; i++) {
		type = i & 1 ? SOCK_SEQPACKET : SOCK_STREAM;
		what = (const char *[]){"stream", "seqpacket", "abstract stream", "abstract seqpacket"}[i];
		name(i >> 1);
		one();
		storm();
	}
	puts("backlog ok");
	return 0;
}
