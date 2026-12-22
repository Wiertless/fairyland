// lxk guest test: O_ASYNC / FIOASYNC with F_SETOWN, F_SETSIG, F_GETOWN(_EX): SIGIO is delivered when input arrives.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); exit(1); } } while (0)

static sigset_t set;
static int get(siginfo_t *i, int ms) {
	struct timespec to = {ms / 1000, (ms % 1000) * 1000000};
	return sigtimedwait(&set, i, &to);
}

int main(void) {
	alarm(30);
	int rt = SIGRTMIN + 3;
	sigemptyset(&set);
	sigaddset(&set, SIGIO);
	sigaddset(&set, rt);
	sigprocmask(SIG_BLOCK, &set, NULL);
	siginfo_t i;
	char b[64];

	int s[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
	CHECK(fcntl(s[0], F_GETOWN) == 0 && fcntl(s[0], F_GETSIG) == 0);
	CHECK(!(fcntl(s[0], F_GETFL) & O_ASYNC));
	// enabled but owned by nobody: nothing
	CHECK(fcntl(s[0], F_SETFL, O_ASYNC | O_NONBLOCK) == 0);
	CHECK((fcntl(s[0], F_GETFL) & (O_ASYNC | O_NONBLOCK)) == (O_ASYNC | O_NONBLOCK));
	CHECK(write(s[1], "a", 1) == 1 && get(&i, 200) == -1);
	CHECK(fcntl(s[0], F_SETOWN, getpid()) == 0 && fcntl(s[0], F_GETOWN) == getpid());
	struct f_owner_ex o = {0};
	CHECK(fcntl(s[0], F_GETOWN_EX, &o) == 0 && o.type == F_OWNER_PID && o.pid == getpid());
	CHECK(write(s[1], "b", 1) == 1);
	CHECK(get(&i, 5000) == SIGIO);
	CHECK(read(s[0], b, sizeof b) == 2);
	// with F_SETSIG the siginfo says which fd and why
	CHECK(fcntl(s[0], F_SETSIG, rt) == 0 && fcntl(s[0], F_GETSIG) == rt);
	int d = dup(s[0]);  // the same open file
	CHECK(fcntl(d, F_GETSIG) == rt && fcntl(d, F_GETOWN) == getpid() && (fcntl(d, F_GETFL) & O_ASYNC));
	CHECK(write(s[1], "c", 1) == 1);
	CHECK(get(&i, 5000) == rt && i.si_code == POLL_IN && i.si_fd == s[0] && (i.si_band & 1));
	CHECK(read(s[0], b, sizeof b) == 1);
	close(d);
	while (get(&i, 100) > 0) {}
	// room to write again, after the writer was told there is none
	while (write(s[0], b, sizeof b) > 0) {}
	CHECK(errno == EAGAIN);
	while (get(&i, 100) > 0) {}
	while (recv(s[1], b, sizeof b, MSG_DONTWAIT) > 0) {}
	int out = 0;
	while (get(&i, 1000) == rt) if (i.si_code == POLL_OUT) { out = 1; break; }
	CHECK(out);
	// off again
	CHECK(fcntl(s[0], F_SETFL, O_NONBLOCK) == 0 && !(fcntl(s[0], F_GETFL) & O_ASYNC));
	while (get(&i, 100) > 0) {}
	CHECK(write(s[1], "d", 1) == 1 && get(&i, 200) == -1);

	// FIOASYNC on a pipe
	int p[2], on = 1, me = getpid();
	CHECK(pipe(p) == 0);
	CHECK(ioctl(p[0], FIOASYNC, &on) == 0 && (fcntl(p[0], F_GETFL) & O_ASYNC));
	CHECK(fcntl(p[0], F_SETOWN, me) == 0);
	CHECK(write(p[1], "e", 1) == 1 && get(&i, 5000) == SIGIO);
	on = 0;
	CHECK(ioctl(p[0], FIOASYNC, &on) == 0 && !(fcntl(p[0], F_GETFL) & O_ASYNC));
	// F_SETOWN_EX to this thread; a bad type
	o = (struct f_owner_ex){F_OWNER_TID, gettid()};
	CHECK(fcntl(p[0], F_SETOWN_EX, &o) == 0 && fcntl(p[0], F_GETOWN_EX, &o) == 0 && o.type == F_OWNER_TID && o.pid == gettid());
	o.type = 9;
	CHECK(fcntl(p[0], F_SETOWN_EX, &o) == -1 && errno == EINVAL);
	CHECK(fcntl(p[0], F_SETSIG, 65) == -1 && errno == EINVAL);

	// another process as owner
	int go[2], done[2];
	CHECK(pipe(go) == 0 && pipe(done) == 0);
	int pid = fork();
	if (!pid) {
		CHECK(write(done[1], "r", 1) == 1);
		CHECK(get(&i, 5000) == SIGIO);
		_exit(0);
	}
	CHECK(read(done[0], b, 1) == 1);
	CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, s) == 0);
	CHECK(fcntl(s[0], F_SETOWN, pid) == 0 && fcntl(s[0], F_SETFL, O_ASYNC) == 0);
	CHECK(write(s[1], "f", 1) == 1);
	int st;
	CHECK(waitpid(pid, &st, 0) == pid && st == 0);
	puts("sigio ok");
	return 0;
}
