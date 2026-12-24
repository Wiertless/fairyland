// epoll + timerfd + signalfd + memfd (event-loop syscalls: libwayland, glib). Prints "events ok".
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <errno.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#define FAIL(...) do { printf("events FAIL: " __VA_ARGS__); printf("\n"); return 1; } while (0)

// fish: an I/O thread polls an eventfd while main runs a child (posix_spawn = vfork) and then writes it.
// lxk once swapped the parent's host fds on vfork: the thread kept polling closed fds and never woke.
static int vf_efd;
static void *vf_poller(void *x) {
	struct pollfd f = {vf_efd, POLLIN, 0};
	return (void *)(long)poll(&f, 1, 5000);
}

static volatile int got_usr2;
static void on_usr2(int s) { got_usr2++; }
static pthread_t main_th;
static void *kicker(void *x) { usleep(100000); pthread_kill(main_th, SIGUSR2); return NULL; }
static long ms_since(const struct timespec *t0) {
	struct timespec t1;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	return (t1.tv_sec - t0->tv_sec) * 1000 + (t1.tv_nsec - t0->tv_nsec) / 1000000;
}
#define ERRNO(call, e, what) do { errno = 0; if ((call) != -1 || errno != (e)) FAIL("%s: errno %d", what, errno); } while (0)

// Linux epoll semantics event loops rely on (libwayland, wlroots, glib, libuv, fish, foot).
static int epoll_semantics(void) {
	int ep = epoll_create1(0), p[2], q[2], s[2];
	struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 0xdeadbeefcafef00dull}, out[8];
	if (ep < 0 || pipe(p) || socketpair(AF_UNIX, SOCK_STREAM, 0, s)) FAIL("setup");
	// errors
	if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev)) FAIL("add");
	ERRNO(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev), EEXIST, "add twice");
	ERRNO(epoll_ctl(ep, EPOLL_CTL_MOD, s[0], &ev), ENOENT, "mod unregistered");
	ERRNO(epoll_ctl(ep, EPOLL_CTL_DEL, s[0], NULL), ENOENT, "del unregistered");
	ERRNO(epoll_ctl(ep, EPOLL_CTL_ADD, 1000, &ev), EBADF, "add bad fd");
	ERRNO(epoll_ctl(1000, EPOLL_CTL_ADD, p[0], &ev), EBADF, "bad epfd");
	ERRNO(epoll_ctl(ep, EPOLL_CTL_ADD, ep, &ev), EINVAL, "self-add");
	ERRNO(epoll_ctl(p[0], EPOLL_CTL_ADD, s[0], &ev), EINVAL, "epfd not epoll");
	ERRNO(epoll_ctl(ep, 99, p[0], &ev), EINVAL, "bad op");
	ERRNO(epoll_wait(ep, out, 0, 0), EINVAL, "maxevents 0");
	ERRNO(epoll_wait(p[0], out, 1, 0), EINVAL, "wait on non-epoll");
	ERRNO(epoll_wait(1000, out, 1, 0), EBADF, "wait bad epfd");
	int mf = memfd_create("reg", 0);
	ERRNO(epoll_ctl(ep, EPOLL_CTL_ADD, mf, &ev), EPERM, "regular file");
	close(mf);
	// level-triggered, data preserved, MOD changes data
	if (write(p[1], "ab", 2) != 2) FAIL("write");
	for (int i = 0; i < 2; i++)
		if (epoll_wait(ep, out, 8, 0) != 1 || out[0].events != EPOLLIN || out[0].data.u64 != 0xdeadbeefcafef00dull) FAIL("level %d", i);
	ev.data.u64 = 42;
	if (epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev) || epoll_wait(ep, out, 8, 0) != 1 || out[0].data.u64 != 42) FAIL("mod data");
	// EPOLLIN|EPOLLOUT on one fd: one entry, events OR'ed
	ev = (struct epoll_event){.events = EPOLLIN | EPOLLOUT, .data.u64 = 77};
	if (write(s[1], "x", 1) != 1 || epoll_ctl(ep, EPOLL_CTL_ADD, s[0], &ev)) FAIL("add in|out");
	int n = epoll_wait(ep, out, 8, 0), seen = 0;
	for (int i = 0; i < n; i++) if (out[i].data.u64 == 77) { seen++; if (out[i].events != (EPOLLIN | EPOLLOUT)) FAIL("in|out events %#x", out[i].events); }
	if (n != 2 || seen != 1) FAIL("in|out merged: n %d seen %d", n, seen);
	// maxevents bounds
	if (epoll_wait(ep, out, 1, 0) != 1) FAIL("maxevents 1");
	// EPOLLONESHOT: disarmed (both directions) until MOD
	ev.events = EPOLLIN | EPOLLOUT | EPOLLONESHOT;
	if (epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) || epoll_ctl(ep, EPOLL_CTL_MOD, s[0], &ev)) FAIL("mod oneshot");
	if (epoll_wait(ep, out, 8, 0) != 1 || out[0].events != (EPOLLIN | EPOLLOUT)) FAIL("oneshot first %#x", out[0].events);
	if (epoll_wait(ep, out, 8, 0) != 0) FAIL("oneshot disarmed");
	ev.events = EPOLLOUT | EPOLLONESHOT;
	if (epoll_ctl(ep, EPOLL_CTL_MOD, s[0], &ev) || epoll_wait(ep, out, 8, 0) != 1 || out[0].events != EPOLLOUT) FAIL("oneshot rearm");
	if (epoll_ctl(ep, EPOLL_CTL_DEL, s[0], NULL)) FAIL("del s");
	// EPOLLET: reported once per new arrival
	ev = (struct epoll_event){.events = EPOLLIN | EPOLLET, .data.u64 = 5};
	if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) || epoll_wait(ep, out, 8, 0) != 1) FAIL("et first");
	if (epoll_wait(ep, out, 8, 0) != 0) FAIL("et again without new data");
	if (write(p[1], "c", 1) != 1 || epoll_wait(ep, out, 8, 0) != 1) FAIL("et new data");
	// HUP / ERR / RDHUP
	ev = (struct epoll_event){.events = EPOLLIN, .data.u64 = 5};
	if (epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev)) FAIL("mod level");
	close(p[1]);
	if (epoll_wait(ep, out, 8, 0) != 1 || out[0].events != (EPOLLIN | EPOLLHUP)) FAIL("pipe hup with data %#x", out[0].events);
	char b[8];
	if (read(p[0], b, sizeof b) != 3) FAIL("drain");
	if (epoll_wait(ep, out, 8, 0) != 1 || out[0].events != EPOLLHUP) FAIL("pipe hup %#x", out[0].events);
	if (pipe(q)) FAIL("pipe q");
	ev = (struct epoll_event){.events = EPOLLOUT, .data.u64 = 6};
	if (epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) || epoll_ctl(ep, EPOLL_CTL_ADD, q[1], &ev)) FAIL("add q");
	close(q[0]);
	if (epoll_wait(ep, out, 8, 0) != 1 || out[0].events != (EPOLLOUT | EPOLLERR)) FAIL("pipe reader gone %#x", out[0].events);
	if (epoll_ctl(ep, EPOLL_CTL_DEL, q[1], NULL)) FAIL("del q");
	close(q[1]);
	ev = (struct epoll_event){.events = EPOLLIN | EPOLLRDHUP, .data.u64 = 8};
	if (epoll_ctl(ep, EPOLL_CTL_ADD, s[0], &ev)) FAIL("add s rdhup");
	close(s[1]);
	if (epoll_wait(ep, out, 8, 0) != 1 || out[0].events != (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) FAIL("socket peer closed %#x", out[0].events);
	ev.events = EPOLLIN;  // RDHUP not requested: not reported; HUP always is
	if (epoll_ctl(ep, EPOLL_CTL_MOD, s[0], &ev) || epoll_wait(ep, out, 8, 0) != 1 || out[0].events != (EPOLLIN | EPOLLHUP))
		FAIL("hup unrequested %#x", out[0].events);
	// closing a registered fd removes it; the reused number can be added again
	int was = s[0];
	close(s[0]);
	close(p[0]);
	if (epoll_wait(ep, out, 8, 0) != 0) FAIL("closed fd still reported");
	if (pipe(q) || dup2(q[0], was) != was) FAIL("fd reuse");
	ev = (struct epoll_event){.events = EPOLLIN, .data.u64 = 9};
	if (epoll_ctl(ep, EPOLL_CTL_ADD, was, &ev)) FAIL("re-add reused fd: errno %d", errno);
	if (epoll_ctl(ep, EPOLL_CTL_DEL, was, NULL)) FAIL("del reused");
	close(was);
	// timeouts
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ev.events = EPOLLIN;
	if (epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &ev) || epoll_wait(ep, out, 8, 50) != 0 || ms_since(&t0) < 40) FAIL("timeout 50 ms");
	if (write(q[1], "y", 1) != 1 || epoll_wait(ep, out, 8, -1) != 1) FAIL("timeout -1 ready");
	close(q[0]); close(q[1]);
	// sigmask: a pending signal that only the temporary mask unblocks interrupts the wait (EINTR), runs its
	// handler, and the old mask is back afterwards
	struct sigaction sa = {.sa_handler = on_usr2};
	sigaction(SIGUSR2, &sa, NULL);
	sigset_t blk, none, cur;
	sigemptyset(&blk); sigaddset(&blk, SIGUSR2); sigemptyset(&none);
	sigprocmask(SIG_BLOCK, &blk, NULL);
	if (pipe(q)) FAIL("pipe");
	for (int k = 0; k < 3; k++) {
		raise(SIGUSR2);
		if (got_usr2 != k) FAIL("usr2 delivered while blocked");
		struct pollfd pf = {q[0], POLLIN, 0};
		fd_set rs; FD_ZERO(&rs); FD_SET(q[0], &rs);
		struct timespec ts = {1, 0};
		long r = k == 0 ? epoll_pwait(ep, out, 8, 1000, &none) : k == 1 ? ppoll(&pf, 1, &ts, &none) : pselect(q[0] + 1, &rs, NULL, NULL, &ts, &none);
		if (r != -1 || errno != EINTR || got_usr2 != k + 1) FAIL("sigmask %d: r %ld errno %d got %d", k, r, errno, got_usr2);
		sigprocmask(SIG_BLOCK, NULL, &cur);
		if (!sigismember(&cur, SIGUSR2)) FAIL("mask not restored after %d", k);
	}
	if (write(q[1], "z", 1) != 1 || epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &ev) || epoll_pwait(ep, out, 8, 0, &none) != 1) FAIL("pwait ready");
	sigprocmask(SIG_BLOCK, NULL, &cur);
	if (!sigismember(&cur, SIGUSR2)) FAIL("mask not restored after events");
	if (epoll_ctl(ep, EPOLL_CTL_DEL, q[0], NULL)) FAIL("del");
	// a signal sent while waiting
	pthread_t th;
	main_th = pthread_self();
	clock_gettime(CLOCK_MONOTONIC, &t0);
	if (pthread_create(&th, NULL, kicker, NULL)) FAIL("thread");
	long r = epoll_pwait(ep, out, 8, 3000, &none);
	if (r != -1 || errno != EINTR || got_usr2 != 4 || ms_since(&t0) > 2000) FAIL("signal while waiting: r %ld got %d", r, got_usr2);
	pthread_join(th, NULL);
	sigprocmask(SIG_UNBLOCK, &blk, NULL);
	close(q[0]); close(q[1]); close(ep);
	return 0;
}

// readv takes the vector as one buffer; writev writes an eventfd once per piece (as the kernel does)
static int vectors(void) {
	uint64_t v = 5, got = 0;
	char *p = (char *)&v, *g = (char *)&got;
	int e = eventfd(0, EFD_NONBLOCK);
	struct iovec w44[2] = {{p, 4}, {p + 4, 4}}, w88[2] = {{p, 8}, {p, 8}}, w84[2] = {{p, 8}, {p, 4}};
	struct iovec r3[3] = {{g, 3}, {g, 0}, {g + 3, 5}}, r4 = {g, 4};
	if (writev(e, w44, 2) != -1 || errno != EINVAL) FAIL("eventfd writev 4+4");
	if (writev(e, w88, 2) != 16 || writev(e, w84, 2) != 8 || writev(e, w44, 0) != 0) FAIL("eventfd writev");
	if (readv(e, &r4, 1) != -1 || errno != EINVAL) FAIL("eventfd readv 4");
	if (readv(e, r3, 0) != 0 || readv(e, r3, 3) != 8 || got != 15) FAIL("eventfd readv %llu", (unsigned long long)got);
	int t = timerfd_create(CLOCK_MONOTONIC, 0);
	struct itimerspec its = {.it_value = {0, 1000000}};
	if (t < 0 || timerfd_settime(t, 0, &its, NULL)) FAIL("timerfd");
	usleep(5000);
	got = 0;
	if (readv(t, &r4, 1) != -1 || errno != EINVAL || readv(t, r3, 3) != 8 || got != 1) FAIL("timerfd readv");
	close(e);
	close(t);
	return 0;
}

// a timerfd ends when it is due: PipeWire's graph runs on one (lxk's were tens of ms late: gaps in the sound)
static int cmp(const void *a, const void *b) { return (int)(*(const long *)a - *(const long *)b); }
static int punctual(void) {
	int t = timerfd_create(CLOCK_MONOTONIC, 0);
	if (t < 0) FAIL("timerfd");
	for (int ms = 5; ms <= 20; ms += 15) {
		long late[21];
		for (int i = 0; i < 21; i++) {
			struct itimerspec its = {.it_value = {0, ms * 1000000}};
			struct timespec a, b;
			uint64_t n;
			clock_gettime(CLOCK_MONOTONIC, &a);
			if (timerfd_settime(t, 0, &its, NULL) || read(t, &n, 8) != 8) FAIL("timerfd");
			clock_gettime(CLOCK_MONOTONIC, &b);
			late[i] = (b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000 - ms * 1000;
		}
		qsort(late, 21, sizeof *late, cmp);
		if (late[10] > 8000) FAIL("a %d ms timerfd is %ld us late (median)", ms, late[10]);
	}
	close(t);
	// sleeps, poll and a condition variable's timeout too
	static const char *const what[] = {"nanosleep", "poll", "futex timeout"};
	for (int k = 0; k < 3; k++) {
		long late[21];
		for (int i = 0; i < 21; i++) {
			struct timespec a, b, w = {0, 8000000};
			static int word;
			clock_gettime(CLOCK_MONOTONIC, &a);
			if (k == 0) nanosleep(&w, NULL);
			else if (k == 1) poll(NULL, 0, 8);
			else syscall(SYS_futex, &word, 128, 0, &w, NULL, 0);
			clock_gettime(CLOCK_MONOTONIC, &b);
			late[i] = (b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000 - 8000;
		}
		qsort(late, 21, sizeof *late, cmp);
		printf("late: %s %ld us (worst %ld)\n", what[k], late[10], late[20]);
		if (late[0] < 0 || late[10] > 5000) FAIL("an 8 ms %s is %ld us late (median)", what[k], late[10]);
	}
	return 0;
}

int main(void) {
	if (vectors() || punctual()) return 1;
	if (epoll_semantics()) return 1;
	int ep = epoll_create1(EPOLL_CLOEXEC), p[2];
	if (ep < 0 || pipe(p)) FAIL("epoll_create1");
	struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 0x1234}, out[4];
	if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev)) FAIL("ctl add");
	if (epoll_wait(ep, out, 4, 0) != 0) FAIL("not ready yet");
	if (write(p[1], "x", 1) != 1 || epoll_wait(ep, out, 4, 1000) != 1 || out[0].data.u64 != 0x1234 || !(out[0].events & EPOLLIN))
		FAIL("pipe readable");
	if (epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) || epoll_wait(ep, out, 4, 0) != 0) FAIL("del");
	if (epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev) == 0) FAIL("mod of unregistered");

	int tf = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
	struct itimerspec its = {.it_value = {0, 20000000}, .it_interval = {0, 10000000}}, g;
	if (tf < 0 || timerfd_settime(tf, 0, &its, NULL)) FAIL("timerfd");
	ev.data.u64 = 7;
	if (epoll_ctl(ep, EPOLL_CTL_ADD, tf, &ev)) FAIL("ctl add timer");
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	if (epoll_wait(ep, out, 4, 1000) != 1 || out[0].data.u64 != 7) FAIL("timer wait");
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	if (ms < 10 || ms > 500) FAIL("timer fired after %ld ms", ms);
	usleep(50000);
	uint64_t n = 0;
	if (read(tf, &n, 8) != 8 || n < 2) FAIL("expirations %llu", (unsigned long long)n);
	if (timerfd_gettime(tf, &g) || g.it_interval.tv_nsec != 10000000) FAIL("gettime");
	its = (struct itimerspec){0};
	timerfd_settime(tf, 0, &its, NULL);
	close(tf);

	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	sigprocmask(SIG_BLOCK, &m, NULL);
	int sf = signalfd(-1, &m, SFD_CLOEXEC);
	if (sf < 0) FAIL("signalfd");
	ev.data.u64 = 9;
	if (epoll_ctl(ep, EPOLL_CTL_ADD, sf, &ev)) FAIL("ctl add signalfd");
	kill(getpid(), SIGUSR1);
	struct signalfd_siginfo si;
	if (epoll_wait(ep, out, 4, 1000) != 1 || out[0].data.u64 != 9) FAIL("signalfd wait");
	if (read(sf, &si, sizeof si) != sizeof si || si.ssi_signo != SIGUSR1) FAIL("siginfo %u", si.ssi_signo);

	int mf = memfd_create("buf", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (mf < 0 || ftruncate(mf, 16384)) FAIL("memfd");
	char *a = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, mf, 0), b[4] = {0};
	if (a == MAP_FAILED) FAIL("memfd mmap");
	strcpy(a, "abc");
	if (pread(mf, b, 3, 0) != 3 || strcmp(b, "abc")) FAIL("memfd shared");
	if (fcntl(mf, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_SEAL) || fcntl(mf, F_GET_SEALS) < 0) FAIL("memfd seals");
	int so = shm_open("/lxk-test", O_RDWR | O_CREAT | O_EXCL, 0600);  // musl: /dev/shm/lxk-test
	if (so < 0 || shm_unlink("/lxk-test") || ftruncate(so, 4096)) FAIL("shm_open");
	close(so);
	vf_efd = eventfd(0, EFD_CLOEXEC);
	pthread_t th;
	if (vf_efd < 0 || pthread_create(&th, NULL, vf_poller, NULL)) FAIL("eventfd/thread");
	usleep(100000);  // poller is inside poll
	pid_t cp;
	char *av[] = {"/bin/true", NULL};
	int st;
	if (posix_spawn(&cp, "/bin/true", NULL, NULL, av, NULL) || waitpid(cp, &st, 0) != cp) FAIL("posix_spawn");
	uint64_t one = 1;
	void *pr;
	if (write(vf_efd, &one, 8) != 8 || pthread_join(th, &pr) || (long)pr != 1) FAIL("poll across vfork: %ld", (long)pr);
	printf("events ok\n");
	return 0;
}
