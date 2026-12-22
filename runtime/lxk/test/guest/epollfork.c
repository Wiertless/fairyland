// fork keeps epoll fds working in the child: the set made before fork still reports, and new entries can be added
// (dbus-daemon --fork; lxk rebuilds the kqueue-backed set in the child)
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
	int ep = epoll_create1(0), a[2], b[2];
	if (ep < 0 || pipe(a) || pipe(b)) return perror("setup"), 1;
	struct epoll_event ev = {.events = EPOLLIN, .data.u64 = 0x1234567890ull};
	if (epoll_ctl(ep, EPOLL_CTL_ADD, a[0], &ev)) return perror("ctl"), 1;
	pid_t p = fork();
	if (p == 0) {
		struct epoll_event got[2];
		write(a[1], "x", 1);
		if (epoll_wait(ep, got, 2, 1000) != 1 || got[0].data.u64 != 0x1234567890ull) _exit(2);
		ev.data.u64 = 7;
		if (epoll_ctl(ep, EPOLL_CTL_ADD, b[0], &ev) || epoll_ctl(ep, EPOLL_CTL_ADD, a[0], &ev) == 0) _exit(3);
		write(b[1], "y", 1);
		if (epoll_wait(ep, got, 2, 1000) != 2) _exit(4);
		_exit(0);
	}
	int st;
	if (waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st)) return printf("epollfork: child status %#x\n", st), 1;
	puts("epollfork ok");
	return 0;
}
