// POSIX record locks (fcntl F_SETLK...): owned by the process, not the fd; lost when the process closes any fd of the
// file, not by a fork; F_GETLK names the holder. Then open file description locks and flock across fork.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("locks: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); fflush(stdout); _exit(1); } } while (0)
static const char *F = "/tmp/lxt-locks";

static struct flock fl(int type, long start, long len) {
	return (struct flock){.l_type = (short)type, .l_whence = SEEK_SET, .l_start = start, .l_len = len};
}
static int set(int fd, int cmd, int type, long start, long len) {
	struct flock l = fl(type, start, len);
	return fcntl(fd, cmd, &l);
}
// What another process sees in the way of a write lock on [start, start + len): holder's pid (0: nothing)
static pid_t held(int fd, long start, long len, struct flock *out) {
	struct flock l = fl(F_WRLCK, start, len);
	CHECK(!fcntl(fd, F_GETLK, &l));
	if (out) *out = l;
	return l.l_type == F_UNLCK ? 0 : l.l_pid;
}
static void reap(pid_t p) {
	int ws;
	CHECK(waitpid(p, &ws, 0) == p && WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
}
#define CHILD(body) do { fflush(stdout); pid_t p_ = fork(); CHECK(p_ >= 0); \
	if (!p_) { alarm(20); int fd = open(F, O_RDWR); CHECK(fd >= 0); (void)fd; body; _exit(0); } reap(p_); } while (0)

static void on_alarm(int s) { (void)s; }
static void put(int fd) { CHECK(write(fd, "x", 1) == 1); }
static void get(int fd) {
	struct pollfd p = {.fd = fd, .events = POLLIN};
	char c;
	int n;
	while ((n = poll(&p, 1, 10000)) < 0 && errno == EINTR) {}
	CHECK(n == 1 && read(fd, &c, 1) == 1);
}

static void posix(void) {
	pid_t me = getpid();
	int fd = open(F, O_RDWR | O_CREAT | O_TRUNC, 0644);
	CHECK(fd >= 0 && write(fd, "0123456789", 10) == 10);
	CHECK(!set(fd, F_SETLK, F_WRLCK, 0, 0) && held(fd, 0, 0, NULL) == 0);  // one's own is never in the way
	CHILD({
		struct flock l;
		CHECK(held(fd, 5, 1, &l) == me && l.l_type == F_WRLCK && l.l_start == 0 && l.l_len == 0 && l.l_whence == SEEK_SET);
		CHECK(set(fd, F_SETLK, F_RDLCK, 3, 1) == -1 && (errno == EAGAIN || errno == EACCES));
	});
	CHILD(;);  // a child that comes and goes (with a copy of the fd) takes nothing away
	CHECK(system("true") == 0);
	CHILD(CHECK(held(fd, 0, 1, NULL) == me));
	// ranges: unlocking the middle splits, a read lock over it replaces
	CHECK(!set(fd, F_SETLK, F_UNLCK, 10, 10));
	CHILD({
		struct flock l;
		CHECK(held(fd, 10, 10, NULL) == 0 && held(fd, 0, 100, &l) == me && l.l_start == 0 && l.l_len == 10);
		CHECK(held(fd, 15, 10, &l) == me && l.l_start == 20 && l.l_len == 0);
		CHECK(!set(fd, F_SETLK, F_WRLCK, 10, 10));
	});
	CHECK(held(fd, 10, 10, NULL) == 0);  // the child's went with it
	CHECK(!set(fd, F_SETLK, F_RDLCK, 0, 10));
	CHILD(CHECK(!set(fd, F_SETLK, F_RDLCK, 0, 10) && set(fd, F_SETLK, F_WRLCK, 0, 10) == -1 && set(fd, F_SETLK, F_RDLCK, 9, 12) == -1));
	// neighbours of one type become one
	CHECK(!set(fd, F_SETLK, F_UNLCK, 0, 0) && !set(fd, F_SETLK, F_WRLCK, 0, 5) && !set(fd, F_SETLK, F_WRLCK, 10, 5) &&
	      !set(fd, F_SETLK, F_WRLCK, 5, 5));
	CHILD({ struct flock l; CHECK(held(fd, 7, 1, &l) == me && l.l_start == 0 && l.l_len == 15); });
	// SEEK_END and a negative length
	struct flock e = {.l_type = F_WRLCK, .l_whence = SEEK_END, .l_start = 0, .l_len = -4};
	CHECK(!set(fd, F_SETLK, F_UNLCK, 0, 0) && !fcntl(fd, F_SETLK, &e));
	CHILD({ struct flock l; CHECK(held(fd, 0, 0, &l) == me && l.l_start == 6 && l.l_len == 4); });
	CHECK(set(fd, F_SETLK, F_WRLCK, -1, 1) == -1 && errno == EINVAL);
	int ro = open(F, O_RDONLY);
	CHECK(ro >= 0 && set(ro, F_SETLK, F_WRLCK, 0, 1) == -1 && errno == EBADF);
	// closing any fd of the file drops every lock on it
	CHECK(!set(fd, F_SETLK, F_WRLCK, 0, 0));
	close(ro);
	CHILD(CHECK(held(fd, 0, 0, NULL) == 0));
	int d = dup(fd);
	CHECK(!set(fd, F_SETLK, F_WRLCK, 0, 0));
	close(d);
	CHILD(CHECK(held(fd, 0, 0, NULL) == 0));

	// waiting: woken by the unlock, by the holder's death, ended by a signal
	int up[2];
	CHECK(!pipe(up));
	for (int how = 0; how < 3; how++) {
		CHECK(!set(fd, F_SETLK, F_UNLCK, 0, 0));
		pid_t h = fork();
		CHECK(h >= 0);
		if (!h) {
			alarm(20);
			int f = open(F, O_RDWR);
			CHECK(!set(f, F_SETLK, F_WRLCK, 0, 1));
			put(up[1]);
			if (how == 2) for (;;) pause();
			usleep(300000);
			if (how == 0) { CHECK(!set(f, F_SETLK, F_UNLCK, 0, 1)); usleep(300000); }
			_exit(0);
		}
		get(up[0]);
		if (how < 2) {
			CHECK(!set(fd, F_SETLKW, F_WRLCK, 0, 1));
			reap(h);
		} else {
			struct sigaction sa = {.sa_handler = on_alarm};
			sigaction(SIGALRM, &sa, NULL);
			alarm(1);
			CHECK(set(fd, F_SETLKW, F_WRLCK, 0, 1) == -1 && errno == EINTR);
			kill(h, SIGKILL);
			CHECK(waitpid(h, NULL, 0) == h);
		}
	}
	// deadlock: we hold 0 and want 1, the child holds 1 and waits for 0
	CHECK(!set(fd, F_SETLK, F_UNLCK, 0, 0) && !set(fd, F_SETLK, F_WRLCK, 0, 1));
	pid_t c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(20);
		int f = open(F, O_RDWR);
		CHECK(!set(f, F_SETLK, F_WRLCK, 1, 1));
		put(up[1]);
		_exit(set(f, F_SETLKW, F_WRLCK, 0, 1) ? 1 : 0);
	}
	get(up[0]);
	usleep(500000);
	CHECK(set(fd, F_SETLKW, F_WRLCK, 1, 1) == -1 && errno == EDEADLK);
	CHECK(!set(fd, F_SETLK, F_UNLCK, 0, 0));
	reap(c);
	// kept by execve
	c = fork();
	CHECK(c >= 0);
	if (!c) {
		alarm(20);
		CHECK(!set(fd, F_SETLK, F_WRLCK, 0, 0));
		char a[16], b[16];
		snprintf(a, sizeof a, "%d", up[1]);
		snprintf(b, sizeof b, "%d", fd);
		execl("/proc/self/exe", "locks", "held", a, b, (char *)NULL);
		_exit(9);
	}
	get(up[0]);
	CHECK(held(fd, 0, 0, NULL) == c);
	kill(c, SIGKILL);
	CHECK(waitpid(c, NULL, 0) == c && held(fd, 0, 0, NULL) == 0);
	close(up[0]); close(up[1]);
	close(fd);
}

static void ofd(void) {
	int a = open(F, O_RDWR), b = open(F, O_RDWR);
	CHECK(a >= 0 && b >= 0);
	CHECK(!set(a, F_OFD_SETLK, F_WRLCK, 0, 0));
	CHECK(set(b, F_OFD_SETLK, F_WRLCK, 0, 0) == -1 && errno == EAGAIN);  // same process, another open file
	CHECK(!set(a, F_OFD_SETLK, F_UNLCK, 0, 0) && !set(a, F_OFD_SETLK, F_WRLCK, 0, 10) && !set(b, F_OFD_SETLK, F_WRLCK, 10, 10));
	CHECK(set(b, F_OFD_SETLK, F_WRLCK, 5, 1) == -1 && errno == EAGAIN && !set(b, F_OFD_SETLK, F_UNLCK, 0, 0));
	CHECK(!set(a, F_OFD_SETLK, F_WRLCK, 0, 0));
	int c = dup(a);
	close(a);
	CHILD(CHECK(!set(c, F_OFD_SETLK, F_WRLCK, 0, 0)));  // shared with the child and by dups
	CHECK(set(b, F_OFD_SETLK, F_WRLCK, 0, 0) == -1);
	close(c);
	CHECK(!set(b, F_OFD_SETLK, F_WRLCK, 0, 0));
	close(b);
	// flock, the same way
	a = open(F, O_RDWR), b = open(F, O_RDWR);
	CHECK(!flock(a, LOCK_EX));
	CHILD(;);
	CHECK(flock(b, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
	close(a);
	CHECK(!flock(b, LOCK_EX | LOCK_NB));
	close(b);
}

int main(int argc, char **argv) {
	if (argc > 3) { alarm(20); put(atoi(argv[2])); for (;;) pause(); }
	posix();
	ofd();
	unlink(F);
	puts("locks ok");
	return 0;
}
