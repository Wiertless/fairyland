// Event fds across fork, dup and SCM_RIGHTS: eventfd (summing counter, EFD_SEMAPHORE, edge-triggered epoll), timerfd,
// signalfd (each process reads its own signals) and inotify (one shared queue and watch list). Every wait has a
// timeout. Prints "eventfork ok".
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
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("eventfork FAIL line %d errno %d\n", __LINE__, errno); exit(1); } } while (0)

static int readable(int fd, int ms) {
	struct pollfd p = {.fd = fd, .events = POLLIN};
	int r = poll(&p, 1, ms);
	CHECK(r >= 0);
	return r;
}

static void reap(pid_t p) {
	int st;
	CHECK(waitpid(p, &st, 0) == p);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("eventfork FAIL child status %#x\n", st); exit(1); }
}

static pid_t child(void) {
	fflush(stdout);
	pid_t p = fork();
	CHECK(p >= 0);
	if (!p) alarm(10);
	return p;
}

static uint64_t get(int fd) {  // 0: nothing to read (nonblocking fd)
	uint64_t v;
	ssize_t n = read(fd, &v, 8);
	if (n < 0 && errno == EAGAIN) return 0;
	CHECK(n == 8);
	return v;
}

static void put(int fd, uint64_t v) { CHECK(write(fd, &v, 8) == 8); }

static void send_fd(int s, int fd) {
	char c = 'f';
	struct iovec iov = {&c, 1};
	union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u;
	struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b};
	struct cmsghdr *h = CMSG_FIRSTHDR(&m);
	h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(h), &fd, sizeof fd);
	CHECK(sendmsg(s, &m, 0) == 1);
}

static int recv_fd(int s) {
	char c;
	struct iovec iov = {&c, 1};
	union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u;
	struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b};
	CHECK(readable(s, 5000) && recvmsg(s, &m, 0) == 1 && CMSG_FIRSTHDR(&m));
	int fd;
	memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof fd);
	return fd;
}

static void eventfd_tests(void) {
	int e = eventfd(3, EFD_NONBLOCK);
	CHECK(e >= 0);
	put(e, 4);
	put(e, 5);
	CHECK(readable(e, 0) && get(e) == 12 && !readable(e, 0) && get(e) == 0);
	uint64_t v = UINT64_MAX;
	CHECK(write(e, &v, 8) == -1 && errno == EINVAL);
	CHECK(write(e, &v, 4) == -1 && errno == EINVAL);
	CHECK(read(e, &v, 4) == -1 && errno == EINVAL);
	put(e, UINT64_MAX - 1);
	v = 1;
	CHECK(write(e, &v, 8) == -1 && errno == EAGAIN && get(e) == UINT64_MAX - 1);

	int s = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
	CHECK(s >= 0 && get(s) == 1 && readable(s, 0) && get(s) == 1 && !readable(s, 0) && get(s) == 0);
	close(s);

	// dup: the object lives while any copy does
	int d = dup(e);
	CHECK(d >= 0 && !close(e));
	put(d, 1);
	CHECK(get(d) == 1);

	// edge-triggered: every write reports once, read or not
	int ep = epoll_create1(0);
	struct epoll_event ev = {.events = EPOLLIN | EPOLLET}, got;
	CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, d, &ev));
	for (int i = 0; i < 3; i++) {
		put(d, 1);
		CHECK(epoll_wait(ep, &got, 1, 2000) == 1);
		CHECK(epoll_wait(ep, &got, 1, 0) == 0);
	}
	CHECK(get(d) == 3);
	close(ep);

	// one counter in both processes; a blocking read in the parent woken by the child
	int b = eventfd(0, 0);
	CHECK(b >= 0);
	put(d, 10);
	pid_t p = child();
	if (!p) {
		CHECK(get(d) == 10);
		put(d, 7);
		usleep(100000);
		put(b, 42);
		_exit(0);
	}
	CHECK(get(b) == 42);
	CHECK(get(d) == 7);
	reap(p);

	// passed over a socket to a process that did not inherit it
	int sp[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sp));
	p = child();
	if (!p) {
		int r = recv_fd(sp[1]);
		CHECK(readable(r, 5000) && get(r) == 5);
		put(r, 6);
		_exit(0);
	}
	int n = eventfd(5, EFD_NONBLOCK);
	CHECK(n >= 0);
	send_fd(sp[0], n);
	reap(p);
	CHECK(get(n) == 6);
	close(n);
	close(b);
	close(d);
	close(sp[0]);
	close(sp[1]);
}

static void arm(int t, long first_ms, long every_ms) {
	struct itimerspec it = {{every_ms / 1000, every_ms % 1000 * 1000000}, {first_ms / 1000, first_ms % 1000 * 1000000}};
	CHECK(!timerfd_settime(t, 0, &it, NULL));
}

static void timerfd_tests(void) {
	int t = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
	CHECK(t >= 0 && get(t) == 0);
	arm(t, 50, 0);
	pid_t p = child();
	if (!p) {
		CHECK(readable(t, 5000) && get(t) == 1);  // consumed here: gone for the parent too
		arm(t, 100000, 0);                        // and re-armed for it
		_exit(0);
	}
	reap(p);
	CHECK(get(t) == 0 && !readable(t, 0));
	struct itimerspec cur;
	CHECK(!timerfd_gettime(t, &cur) && cur.it_value.tv_sec >= 90);

	// periodic: expirations add up; re-arming drops them
	arm(t, 10, 10);
	usleep(100000);
	CHECK(get(t) >= 5);
	CHECK(readable(t, 2000));
	arm(t, 0, 0);
	CHECK(!readable(t, 50) && get(t) == 0);

	int d = dup(t);
	CHECK(d >= 0 && !close(t));
	arm(d, 20, 0);
	CHECK(readable(d, 5000) && get(d) == 1);

	int sp[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sp));
	p = child();
	if (!p) {
		int r = recv_fd(sp[1]);
		CHECK(readable(r, 5000) && get(r) == 1);
		_exit(0);
	}
	arm(d, 20, 0);
	send_fd(sp[0], d);
	reap(p);
	CHECK(get(d) == 0);

	// absolute time on the realtime clock, blocking read
	int a = timerfd_create(CLOCK_REALTIME, 0);
	struct itimerspec it = {0};
	CHECK(a >= 0 && !clock_gettime(CLOCK_REALTIME, &it.it_value));
	it.it_value.tv_nsec += 30000000;
	if (it.it_value.tv_nsec >= 1000000000) it.it_value.tv_sec++, it.it_value.tv_nsec -= 1000000000;
	CHECK(!timerfd_settime(a, TFD_TIMER_ABSTIME, &it, NULL) && get(a) == 1);
	close(a);
	close(d);
	close(sp[0]);
	close(sp[1]);
}

static int sig_of(int fd) {
	struct signalfd_siginfo si;
	ssize_t n = read(fd, &si, sizeof si);
	if (n < 0 && errno == EAGAIN) return 0;
	CHECK(n == sizeof si);
	return (int)si.ssi_signo;
}

static void signalfd_tests(void) {
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	sigaddset(&m, SIGUSR2);
	CHECK(!sigprocmask(SIG_BLOCK, &m, NULL));
	int s = signalfd(-1, &m, SFD_NONBLOCK), d = dup(s), up[2];
	CHECK(s >= 0 && d >= 0 && !pipe(up));
	pid_t p = child();
	if (!p) {
		CHECK(!close(s));  // the dup keeps it
		CHECK(!kill(getpid(), SIGUSR1) && readable(d, 5000) && sig_of(d) == SIGUSR1);
		CHECK(write(up[1], "r", 1) == 1);
		CHECK(readable(d, 5000) && sig_of(d) == SIGUSR2);  // sent to us by the parent
		CHECK(sig_of(d) == 0);
		_exit(0);
	}
	char c;
	CHECK(readable(up[0], 5000) && read(up[0], &c, 1) == 1);
	CHECK(!readable(s, 0));  // the child's signal is not ours
	CHECK(!kill(p, SIGUSR2));
	reap(p);
	CHECK(!readable(s, 0));
	CHECK(!close(s) && !kill(getpid(), SIGUSR1) && readable(d, 5000) && sig_of(d) == SIGUSR1);
	close(d);
	close(up[0]);
	close(up[1]);
}

// The next event on fd: its watch descriptor, the name into name. 0: none within ms.
static int next_event(int fd, char *name, int ms) {
	static char buf[4096];
	static int n, at;
	if (at >= n) {
		if (!readable(fd, ms)) return 0;
		n = (int)read(fd, buf, sizeof buf);
		at = 0;
		CHECK(n > 0);
	}
	struct inotify_event *e = (void *)(buf + at);
	at += (int)(sizeof *e + e->len);
	strcpy(name, e->len ? e->name : "");
	return e->wd;
}

static void touch(const char *dir, const char *name) {
	char p[256];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	int fd = open(p, O_CREAT | O_WRONLY, 0600);
	CHECK(fd >= 0 && !close(fd));
}

static void inotify_tests(void) {
	char a[] = "/tmp/evfA.XXXXXX", b[] = "/tmp/evfB.XXXXXX", name[256], path[256];
	CHECK(mkdtemp(a) && mkdtemp(b));
	int in = inotify_init1(IN_NONBLOCK), up[2], down[2];
	CHECK(in >= 0 && !pipe(up) && !pipe(down));
	int wa = inotify_add_watch(in, a, IN_CREATE);
	CHECK(wa > 0);
	pid_t p = child();
	if (!p) {
		int wb = inotify_add_watch(in, b, IN_CREATE);  // added here, seen by the parent
		CHECK(wb > 0 && wb != wa);
		CHECK(write(up[1], &wb, sizeof wb) == sizeof wb);
		char c;
		CHECK(readable(down[0], 5000) && read(down[0], &c, 1) == 1);
		CHECK(next_event(in, name, 5000) == wa && !strcmp(name, "two"));
		CHECK(!inotify_rm_watch(in, wa));  // removed for both
		_exit(0);
	}
	int wb = 0;
	CHECK(readable(up[0], 5000) && read(up[0], &wb, sizeof wb) == sizeof wb);
	touch(b, "one");
	CHECK(next_event(in, name, 5000) == wb && !strcmp(name, "one"));
	touch(a, "two");  // left for the child to read
	CHECK(write(down[1], "g", 1) == 1);
	reap(p);
	CHECK(inotify_rm_watch(in, wa) == -1 && errno == EINVAL);
	CHECK(next_event(in, name, 5000) == wa);  // IN_IGNORED
	CHECK(!next_event(in, name, 0));

	// a dup keeps the instance
	int d = dup(in);
	CHECK(d >= 0 && !close(in));
	touch(b, "three");
	CHECK(next_event(d, name, 5000) == wb && !strcmp(name, "three"));
	close(d);
	const char *f[] = {"one", "three"};
	for (int i = 0; i < 2; i++) { snprintf(path, sizeof path, "%s/%s", b, f[i]); unlink(path); }
	snprintf(path, sizeof path, "%s/two", a);
	unlink(path);
	rmdir(a);
	rmdir(b);
}

int main(void) {
	alarm(30);
	eventfd_tests();
	timerfd_tests();
	signalfd_tests();
	inotify_tests();
	puts("eventfork ok");
	return 0;
}
