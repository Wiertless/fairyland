// wait4/waitid process-group filtering (pid == 0, pid < -1, P_PGID).
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("waitpg: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)

int main(void) {
	int p1[2], p2[2], up[2];  // up: c2 says it is ready (over p2 it could read its own byte)
	CHECK(!pipe(p1) && !pipe(p2) && !pipe(up));
	// c1 stays in our process group; c2 moves to its own process group.
	pid_t c1 = fork();
	CHECK(c1 >= 0);
	if (!c1) { char b; (void)!read(p1[0], &b, 1); _exit(11); }
	pid_t c2 = fork();
	CHECK(c2 >= 0);
	if (!c2) {
		setpgid(0, 0);
		char b;
		(void)!write(up[1], "r", 1);
		(void)!read(p2[0], &b, 1);
		_exit(22);
	}
	char b;
	CHECK(read(up[0], &b, 1) == 1);
	(void)setpgid(c2, c2);  // ensure parent sees it before waiting

	// c2 is not in our pgid, so waitpid(0, WNOHANG) must not reap c2.
	int ws = 0;
	CHECK(waitpid(0, &ws, WNOHANG) == 0);
	// Let c1 exit, then reap it via waitpid(0).
	CHECK(write(p1[1], "g", 1) == 1);
	CHECK(waitpid(0, &ws, 0) == c1 && WIFEXITED(ws) && WEXITSTATUS(ws) == 11);
	// waitpid(0) now returns ECHILD (only c2 remains, in another pgid).
	CHECK(waitpid(0, &ws, WNOHANG) == -1 && errno == ECHILD);
	// Reap c2 by its process group via waitid(P_PGID).
	CHECK(write(p2[1], "g", 1) == 1);
	siginfo_t si = {0};
	CHECK(waitid(P_PGID, (id_t)c2, &si, WEXITED) == 0 && si.si_pid == c2 && si.si_status == 22);
	puts("waitpg ok");
	return 0;
}
