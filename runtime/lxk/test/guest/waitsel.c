// wait4/waitid selection (values per wait4(2)/waitid(2); valid on Linux too): pid 0 / -pgid / pid, setpgid children,
// waitid P_PID (id <= 0 is EINVAL) / P_PGID / P_ALL, WNOHANG, WNOWAIT, WEXITED|WSTOPPED|WCONTINUED,
// WSTOPPED or WCONTINUED without WEXITED, invalid options.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("waitsel: FAIL %s (line %d, errno %d)\n", #c, __LINE__, errno); return 1; } } while (0)

// child: join group pg (-1: stay), say so, wait for a byte on gate, exit with code
static pid_t kid(int pg, int code, int gate[2], int rdy[2]) {
	pid_t p = fork();
	if (p) return p;
	if (pg >= 0 && setpgid(0, pg)) _exit(99);
	(void)!write(rdy[1], "r", 1);
	char b;
	(void)!read(gate[0], &b, 1);
	_exit(code);
}

int main(void) {
	int ga[2], gb[2], gd[2], rdy[2], ws = 0;
	char b;
	CHECK(!pipe(ga) && !pipe(gb) && !pipe(gd) && !pipe(rdy));
	CHECK(waitpid(-1, &ws, WNOHANG) == -1 && errno == ECHILD);
	pid_t a = kid(-1, 1, ga, rdy);  // our group
	CHECK(a > 0 && read(rdy[0], &b, 1) == 1);
	pid_t pb = kid(0, 2, gb, rdy);  // own group
	CHECK(pb > 0 && read(rdy[0], &b, 1) == 1);
	pid_t d = kid(pb, 3, gd, rdy);  // joins pb's group
	CHECK(d > 0 && read(rdy[0], &b, 1) == 1);
	CHECK(getpgid(pb) == pb && getpgid(d) == pb && getpgid(a) == getpgrp());

	// nothing has exited: WNOHANG gives 0 for every selector that matches a child
	CHECK(waitpid(0, &ws, WNOHANG) == 0 && waitpid(-pb, &ws, WNOHANG) == 0 && waitpid(d, &ws, WNOHANG) == 0);
	CHECK(waitpid(-999999, &ws, WNOHANG) == -1 && errno == ECHILD);  // no such group
	CHECK(waitpid(999999, &ws, WNOHANG) == -1 && errno == ECHILD);   // not our child
	// waitid: P_PID needs a positive id
	siginfo_t si = {0};
	CHECK(waitid(P_PID, 0, &si, WEXITED | WNOHANG) == -1 && errno == EINVAL);
	CHECK(waitid(P_PID, (id_t)-1, &si, WEXITED | WNOHANG) == -1 && errno == EINVAL);
	// P_ALL / P_PGID(0 = ours) / P_PID with WNOHANG: running children give 0 and si_pid 0
	si.si_pid = 77;
	CHECK(waitid(P_ALL, 0, &si, WEXITED | WNOHANG) == 0 && si.si_pid == 0);
	si.si_pid = 77;
	CHECK(waitid(P_PGID, pb, &si, WEXITED | WNOHANG) == 0 && si.si_pid == 0);
	si.si_pid = 77;
	CHECK(waitid(P_PID, d, &si, WEXITED | WSTOPPED | WCONTINUED | WNOHANG) == 0 && si.si_pid == 0);

	// WSTOPPED / WCONTINUED alone are valid; no event kind, or an unknown option, is not
	si.si_pid = 77;
	CHECK(waitid(P_ALL, 0, &si, WSTOPPED | WNOHANG) == 0 && si.si_pid == 0);
	CHECK(waitid(P_PID, d, &si, WCONTINUED | WNOHANG) == 0 && si.si_pid == 0);
	CHECK(waitid(P_ALL, 0, &si, WNOHANG) == -1 && errno == EINVAL);
	CHECK(waitid(P_ALL, 0, &si, WEXITED | 0x100) == -1 && errno == EINVAL);
	CHECK(waitid(P_PGID, (id_t)-1, &si, WEXITED | WNOHANG) == -1 && errno == EINVAL);
	CHECK(waitpid(-1, &ws, WNOHANG | WUNTRACED | WCONTINUED) == 0);
	CHECK(waitpid(-1, &ws, WNOHANG | WEXITED) == -1 && errno == EINVAL);  // WEXITED is waitid's only

	// d exits: -pb finds it (not pb itself, not a); WNOWAIT leaves it waitable
	CHECK(write(gd[1], "g", 1) == 1);
	CHECK(waitid(P_PID, d, &si, WEXITED | WNOWAIT) == 0 && si.si_pid == d && si.si_code == CLD_EXITED && si.si_status == 3);
	CHECK(waitid(P_PGID, pb, &si, WEXITED | WSTOPPED | WCONTINUED | WNOWAIT) == 0 && si.si_pid == d);
	CHECK(waitid(P_PID, d, &si, WSTOPPED) == -1 && errno == ECHILD);  // a zombie will never stop
	CHECK(waitpid(-pb, &ws, 0) == d && WIFEXITED(ws) && WEXITSTATUS(ws) == 3);
	CHECK(waitpid(d, &ws, WNOHANG) == -1 && errno == ECHILD);  // reaped
	CHECK(waitpid(-pb, &ws, WNOHANG) == 0);  // pb still runs
	// pb exits: P_PGID of its group
	CHECK(write(gb[1], "g", 1) == 1);
	CHECK(waitid(P_PGID, pb, &si, WEXITED) == 0 && si.si_pid == pb && si.si_status == 2 && si.si_code == CLD_EXITED);
	CHECK(waitpid(-pb, &ws, WNOHANG) == -1 && errno == ECHILD);
	// a is the only child left, in our group: pid 0 and P_PGID 0 both match
	CHECK(waitpid(0, &ws, WNOHANG) == 0);
	CHECK(write(ga[1], "g", 1) == 1);
	CHECK(waitid(P_PGID, 0, &si, WEXITED) == 0 && si.si_pid == a && si.si_status == 1);
	CHECK(waitid(P_ALL, 0, &si, WEXITED | WNOHANG) == -1 && errno == ECHILD);

	// pid 0 reaps a group member; P_ALL reaps whatever is left
	pid_t e = kid(-1, 5, ga, rdy), f = kid(0, 6, gb, rdy);
	CHECK(read(rdy[0], &b, 1) == 1 && read(rdy[0], &b, 1) == 1);
	CHECK(write(ga[1], "g", 1) == 1 && waitpid(0, &ws, 0) == e && WEXITSTATUS(ws) == 5);
	CHECK(write(gb[1], "g", 1) == 1);
	CHECK(waitid(P_ALL, 0, &si, WEXITED | WSTOPPED | WCONTINUED) == 0 && si.si_pid == f && si.si_status == 6);
	puts("waitsel ok");
	return 0;
}
