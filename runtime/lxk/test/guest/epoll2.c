// epoll: a registration lives as long as the open file (a dup keeps it), EPOLLEXCLUSIVE / WAKEUP, nested epoll
// fds (also polled, and in a fork child), registrations without IN/OUT interest, small result arrays, thousands of
// registrations. Prints "epoll2 ok".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("epoll2 FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)
#define ERR(call, e) do { errno = 0; CHECK((call) == -1 && errno == (e)); } while (0)

static int add(int ep, int fd, uint32_t ev, uint64_t data) {
	struct epoll_event e = {.events = ev, .data.u64 = data};
	return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
}

static int wp;
static void *later(void *x) { usleep(100000); (void)!write(wp, "l", 1); return NULL; }

int main(void) {
	alarm(60);
	struct epoll_event out[16], e = {.events = EPOLLIN};
	int ep = epoll_create1(0), p[2], q[2];
	char c;
	CHECK(ep >= 0 && !pipe(p));
	// the registration stays while a dup holds the file open; the number is free again
	CHECK(!add(ep, p[0], EPOLLIN, 1));
	int d = dup(p[0]);
	CHECK(d >= 0 && !close(p[0]));
	CHECK(write(p[1], "a", 1) == 1);
	CHECK(epoll_wait(ep, out, 16, 1000) == 1 && out[0].data.u64 == 1 && out[0].events == EPOLLIN);
	ERR(epoll_ctl(ep, EPOLL_CTL_MOD, d, &e), ENOENT);
	CHECK(!pipe(q) && q[0] == p[0]);  // the same number, another file
	CHECK(!add(ep, q[0], EPOLLIN, 2) && epoll_wait(ep, out, 16, 0) == 1 && out[0].data.u64 == 1);
	CHECK(!close(d) && epoll_wait(ep, out, 16, 0) == 0);  // the last one: gone
	CHECK(write(q[1], "b", 1) == 1 && epoll_wait(ep, out, 16, 0) == 1 && out[0].data.u64 == 2);
	close(p[1]); close(q[0]); close(q[1]);
	CHECK(epoll_wait(ep, out, 16, 0) == 0);

	// EPOLLEXCLUSIVE, EPOLLWAKEUP
	CHECK(!pipe(p) && !add(ep, p[0], EPOLLIN | EPOLLEXCLUSIVE | EPOLLWAKEUP, 3));
	e.events = EPOLLIN;
	ERR(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &e), EINVAL);
	CHECK(write(p[1], "x", 1) == 1 && epoll_wait(ep, out, 16, 0) == 1 && out[0].events == EPOLLIN);
	CHECK(!epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL));
	ERR(add(ep, p[0], EPOLLIN | EPOLLEXCLUSIVE | EPOLLONESHOT, 3), EINVAL);
	CHECK(!add(ep, p[0], EPOLLIN, 3));
	e.events = EPOLLIN | EPOLLEXCLUSIVE;
	ERR(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &e), EINVAL);
	CHECK(!epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) && read(p[0], &c, 1) == 1);

	// nested: an epoll fd is readable while it has events
	int in = epoll_create1(0), out2 = epoll_create1(0);
	CHECK(in >= 0 && out2 >= 0 && !add(in, p[0], EPOLLIN, 4) && !add(ep, in, EPOLLIN, 5) && !add(out2, ep, EPOLLIN, 6));
	struct pollfd pf = {in, POLLIN, 0};
	CHECK(epoll_wait(out2, out, 16, 0) == 0 && poll(&pf, 1, 0) == 0);
	wp = p[1];
	pthread_t th;
	CHECK(!pthread_create(&th, NULL, later, NULL));
	CHECK(epoll_wait(out2, out, 16, 3000) == 1 && out[0].data.u64 == 6);
	pthread_join(th, NULL);
	CHECK(poll(&pf, 1, 0) == 1 && epoll_wait(ep, out, 16, 0) == 1 && out[0].data.u64 == 5);
	CHECK(epoll_wait(in, out, 16, 0) == 1 && out[0].data.u64 == 4 && read(p[0], &c, 1) == 1);
	CHECK(epoll_wait(out2, out, 16, 0) == 0 && poll(&pf, 1, 0) == 0);
	ERR(add(in, ep, EPOLLIN, 0), ELOOP);
	ERR(add(in, out2, EPOLLIN, 0), ELOOP);
	// what was read since is no news, to a poll that waits and to a one-shot registration either, and later data is
	int once = epoll_create1(0);
	CHECK(once >= 0 && write(p[1], "s", 1) == 1 && epoll_wait(in, out, 16, 0) == 1 && read(p[0], &c, 1) == 1);
	CHECK(!add(once, in, EPOLLIN | EPOLLONESHOT, 7) && epoll_wait(once, out, 16, 20) == 0);
	CHECK(write(p[1], "t", 1) == 1 && epoll_wait(in, out, 16, 0) == 1 && read(p[0], &c, 1) == 1);
	CHECK(!pthread_create(&th, NULL, later, NULL));
	CHECK(poll(&pf, 1, 3000) == 1 && pf.revents == POLLIN && epoll_wait(once, out, 16, 0) == 1 && out[0].data.u64 == 7);
	CHECK(epoll_wait(once, out, 16, 0) == 0);  // it has fired
	pthread_join(th, NULL);
	CHECK(read(p[0], &c, 1) == 1);
	close(once); close(in); close(out2);
	// looking at an epoll fd takes nothing from it: edges and one-shot events are still there
	for (int i = 0; i < 2; i++) {
		CHECK((in = epoll_create1(0)) >= 0 && (out2 = epoll_create1(0)) >= 0);
		CHECK(!add(in, p[0], EPOLLIN | (i ? EPOLLET : EPOLLONESHOT), 4) && !add(out2, in, EPOLLIN, 6));
		CHECK(write(p[1], "e", 1) == 1);
		pf = (struct pollfd){in, POLLIN, 0};
		for (int k = 0; k < 3; k++) CHECK(poll(&pf, 1, 0) == 1 && epoll_wait(out2, out, 16, 0) == 1 && out[0].data.u64 == 6);
		CHECK(epoll_wait(in, out, 16, 0) == 1 && out[0].data.u64 == 4 && epoll_wait(in, out, 16, 0) == 0);
		CHECK(poll(&pf, 1, 0) == 0 && read(p[0], &c, 1) == 1);
		close(in); close(out2);
	}
	close(p[0]); close(p[1]);

	// both directions of an fd come in one result, however small the array; one-shot disarms both
	int two[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, two) && write(two[1], "2", 1) == 1);
	CHECK(!add(ep, two[0], EPOLLIN | EPOLLOUT, 9));
	for (int i = 0; i < 3; i++) CHECK(epoll_wait(ep, out, 1, 0) == 1 && out[0].events == (EPOLLIN | EPOLLOUT));
	e = (struct epoll_event){.events = EPOLLIN | EPOLLOUT | EPOLLONESHOT, .data.u64 = 9};
	CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, two[0], &e));
	CHECK(epoll_wait(ep, out, 1, 0) == 1 && out[0].events == (EPOLLIN | EPOLLOUT) && epoll_wait(ep, out, 1, 0) == 0);
	close(two[0]); close(two[1]);

	// a closed fd in poll's array is an event
	struct pollfd none[2] = {{two[0], POLLIN, 0}, {-1, POLLIN, 7}};
	CHECK(poll(none, 2, 5000) == 1 && none[0].revents == POLLNVAL && !none[1].revents);

	// a fork child waits on sets that watch each other (the outer one has the lower number)
	int outer = epoll_create1(0), inner = epoll_create1(0), st;
	CHECK(outer >= 0 && inner > outer && !pipe(p) && !add(outer, inner, EPOLLIN, 1) && !add(inner, p[0], EPOLLIN, 2));
	pid_t k = fork();
	CHECK(k >= 0);
	if (!k) _exit(!(epoll_wait(outer, out, 1, 5000) == 1 && out[0].data.u64 == 1 && epoll_wait(inner, out, 1, 0) == 1 && out[0].data.u64 == 2));
	CHECK(write(p[1], "f", 1) == 1 && waitpid(k, &st, 0) == k && st == 0);
	close(outer); close(inner); close(p[0]); close(p[1]);

	// interest in neither direction: only hangups and errors, and waiting does not end early for data
	int sv[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv) && !add(ep, sv[0], 0, 7) && !pipe(p) && !add(ep, p[1], 0, 8));
	CHECK(write(sv[1], "d", 1) == 1);
	CHECK(epoll_wait(ep, out, 16, 100) == 0);
	CHECK(!close(p[0]) && epoll_wait(ep, out, 16, 1000) == 1 && out[0].data.u64 == 8 && out[0].events == EPOLLERR);
	close(p[1]);
	CHECK(!close(sv[1]) && epoll_wait(ep, out, 16, 1000) == 1 && out[0].data.u64 == 7 && (out[0].events & EPOLLHUP) &&
	      !(out[0].events & (EPOLLIN | EPOLLOUT)));
	close(sv[0]);

	// 6000 registrations
	struct rlimit rl = {1024, 1024};
	setrlimit(RLIMIT_NOFILE, &rl);
	int fds[900], eps[8], n = 0;
	CHECK(!pipe(p));
	for (; n < 900; n++) CHECK((fds[n] = dup(p[0])) >= 0);
	for (int i = 0; i < 8; i++) {
		CHECK((eps[i] = epoll_create1(0)) >= 0);
		for (int k = 0; k < 800; k++) CHECK(!add(eps[i], fds[k], EPOLLIN, (uint64_t)k));
	}
	CHECK(write(p[1], "m", 1) == 1);
	for (int i = 0; i < 8; i++) {
		static struct epoll_event big[1000];
		CHECK(epoll_wait(eps[i], big, 1000, 0) == 800);
		close(eps[i]);
	}
	for (int i = 0; i < n; i++) close(fds[i]);
	close(ep);
	printf("epoll2 ok\n");
	return 0;
}
