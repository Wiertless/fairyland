// epoll + timerfd + signalfd + memfd (event-loop syscalls: libwayland, glib). Prints "events ok".
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#define FAIL(...) do { printf("events FAIL: " __VA_ARGS__); printf("\n"); return 1; } while (0)

// fish: an I/O thread polls an eventfd while main runs a child (posix_spawn = vfork) and then writes it.
// lxk once swapped the parent's host fds on vfork: the thread kept polling closed fds and never woke.
static int vf_efd;
static void *vf_poller(void *x) {
	struct pollfd f = {vf_efd, POLLIN, 0};
	return (void *)(long)poll(&f, 1, 5000);
}

int main(void) {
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

	int mf = memfd_create("buf", MFD_CLOEXEC);
	if (mf < 0 || ftruncate(mf, 16384)) FAIL("memfd");
	char *a = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, mf, 0), b[4] = {0};
	if (a == MAP_FAILED) FAIL("memfd mmap");
	strcpy(a, "abc");
	if (pread(mf, b, 3, 0) != 3 || strcmp(b, "abc")) FAIL("memfd shared");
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
