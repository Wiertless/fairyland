// Linux credentials: set*id rules (an unprivileged process cannot get root back), /proc/self/status, and a
// set-user-ID image (dbus-daemon-launch-helper: run by messagebus, setuid root) running with its owner as euid.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("creds: FAIL %s (line %d)\n", #c, __LINE__); return 1; } } while (0)

static int status_uid(uid_t *r, uid_t *e) {
	FILE *f = fopen("/proc/self/status", "r");
	char l[256];
	int ok = 0;
	while (f && fgets(l, sizeof l, f)) if (sscanf(l, "Uid:\t%u\t%u", r, e) == 2) ok = 1;
	if (f) fclose(f);
	return ok;
}

int main(int argc, char **argv) {
	if (argc > 1 && !strcmp(argv[1], "child")) {  // run as the set-user-ID copy, started by uid 1000
		uid_t r, e, s;
		CHECK(!getresuid(&r, &e, &s));
		CHECK(r == 1000 && e == 100 && s == 100);
		CHECK(getauxval(AT_SECURE) == 1);
		CHECK(setuid(1000) == 0 && geteuid() == 1000 && setuid(100) == 0);  // saved id lets it switch back
		return 0;
	}
	alarm(50);
	CHECK(getuid() == 0 && geteuid() == 0);
	// a set-user-ID copy owned by 100:101
	const char *cp = "/tmp/creds-suid";
	char cmd[512];
	snprintf(cmd, sizeof cmd, "cp %s %s && chown 100:101 %s && chmod 4755 %s", argv[0], cp, cp, cp);
	CHECK(system(cmd) == 0);
	struct stat st;
	CHECK(!stat(cp, &st) && (st.st_mode & 04000) && st.st_uid == 100);
	pid_t p = fork();
	if (!p) {
		if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) _exit(10);
		if (setuid(0) == 0 || seteuid(0) == 0 || getuid() != 1000) _exit(11);  // no way back to root
		uid_t r = 0, e = 0;
		if (!status_uid(&r, &e) || r != 1000 || e != 1000) _exit(12);
		execl(cp, cp, "child", (char *)0);
		_exit(13);
	}
	int ws;
	CHECK(waitpid(p, &ws, 0) == p && WIFEXITED(ws));
	if (WEXITSTATUS(ws)) { printf("creds: FAIL child status %d\n", WEXITSTATUS(ws)); return 1; }
	CHECK(getuid() == 0);  // the parent is still root
	unlink(cp);
	// SO_PEERCRED: a client that dropped to 1000:1001 shows those ids to the server (dbus policies by user)
	struct sockaddr_un a = {.sun_family = AF_UNIX};
	snprintf(a.sun_path, sizeof a.sun_path, "/tmp/creds-%d.sock", getpid());
	unlink(a.sun_path);
	int ls = socket(AF_UNIX, SOCK_STREAM, 0);
	CHECK(ls >= 0 && !bind(ls, (struct sockaddr *)&a, sizeof a) && !listen(ls, 1) && !chmod(a.sun_path, 0666));  // others may connect
	if (!(p = fork())) {
		if (setresgid(1001, 1001, 1001) || setresuid(1000, 1000, 1000)) _exit(10);
		int c = socket(AF_UNIX, SOCK_STREAM, 0);
		char b;
		if (c < 0 || connect(c, (struct sockaddr *)&a, sizeof a)) _exit(11);
		(void)!read(c, &b, 1);  // until the server has looked
		_exit(0);
	}
	int cs = accept(ls, NULL, NULL);
	struct ucred uc = {0};
	socklen_t ul = sizeof uc;
	CHECK(cs >= 0 && !getsockopt(cs, SOL_SOCKET, SO_PEERCRED, &uc, &ul));
	if (uc.pid != p || uc.uid != 1000 || uc.gid != 1001) { printf("creds: FAIL peercred %d %u %u\n", uc.pid, uc.uid, uc.gid); return 1; }
	close(cs);
	CHECK(waitpid(p, &ws, 0) == p && WIFEXITED(ws) && !WEXITSTATUS(ws));
	unlink(a.sun_path);
	// SO_PASSCRED / SCM_CREDENTIALS on AF_UNIX recvmsg (GDBus peer-to-peer servers)
	int sv[2];
	CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv));
	int one = 1;
	CHECK(!setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof one));
	if (!(p = fork())) {
		close(sv[0]);  // the parent's end: held open here, the read below would never see it close
		if (setresgid(1002, 1002, 1002) || setresuid(1003, 1003, 1003)) _exit(10);
		if (send(sv[1], "z", 1, 0) != 1) _exit(11);
		char ch;
		(void)!read(sv[1], &ch, 1);
		_exit(0);
	}
	char db = 0, cbuf[CMSG_SPACE(sizeof(struct ucred))];
	struct iovec iov = {&db, 1};
	struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf};
	CHECK(recvmsg(sv[0], &msg, 0) == 1 && db == 'z');
	struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
	CHECK(cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_CREDENTIALS && cm->cmsg_len >= CMSG_LEN(sizeof(struct ucred)));
	struct ucred sc = {0};
	memcpy(&sc, CMSG_DATA(cm), sizeof sc);
	CHECK(sc.pid == p && sc.uid == 1003 && sc.gid == 1002);
	close(sv[0]); close(sv[1]);
	CHECK(waitpid(p, &ws, 0) == p && WIFEXITED(ws) && !WEXITSTATUS(ws));
	puts("creds ok");
	return 0;
}
